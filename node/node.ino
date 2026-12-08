// node/node.ino
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <HX711.h>
#include <Preferences.h>
#include "soc/soc.h"
#include "soc/rtc_cntl_reg.h"
#include "msg.h"
#if __has_include("secrets.h")
#include "secrets.h"          // WIFI_SSID / WIFI_PASS / OTA_PASSWORD (คัดลอกจาก secrets.example.h)
#endif

// ===== แก้ 3 ค่านี้ =====
uint8_t GATEWAY_MAC[6] = {0x88, 0x13, 0xBF, 0x0D, 0x25, 0x98};  // MAC จาก test blink ของ GATEWAY
const uint8_t WIFI_CHANNEL = 4;                                  // ช่องที่ gateway พิมพ์ออกมา (ใช้เฉพาะตอนไม่ได้ต่อ WiFi)
const float CAL_FACTOR = 1113.43f;                                // จาก 2.6
// ========================

// ===== โหมดน้ำหนักจำลอง =====
// 0 = ใช้ load cell จริง (ค่าเริ่มต้น ตอนนี้ load cell ใช้ได้แล้ว)
// 1 = ไม่แตะ HX711 เลย ใช้น้ำหนักจำลองแทน (HC-SR04 ยังอ่านค่าจริง) ไว้เทสเมื่อ load cell มีปัญหา
// PlatformIO: ใส่ -DMOCK_WEIGHT=1 ใน build_flags ของ env:node ก็ได้
#ifndef MOCK_WEIGHT
#define MOCK_WEIGHT 0
#endif
const float    MOCK_FULL_G  = 350.0f;          // แก้วเต็ม (แก้ว + น้ำ)
const float    MOCK_EMPTY_G = 120.0f;          // แก้วเปล่า ต่ำกว่านี้ = เติมน้ำใหม่อัตโนมัติ
const float    MOCK_SIP_G   = 25.0f;           // จิบหนึ่งครั้ง
const uint32_t MOCK_SIP_EVERY_MS = 60000;      // จิบอัตโนมัติทุก 1 นาที (0 = ปิด ใช้คำสั่ง Serial อย่างเดียว)
// ===================================================================

// ===== E6: OTA ผ่าน WiFi (เปิดตลอดไว้ทำงานสะดวก) =====
// 1 = node ต่อ WiFi เดียวกับ gateway แล้วเปิด ArduinoOTA ค้างไว้ตลอดที่บอร์ดตื่นอยู่
//     ได้ช่อง WiFi ตรงกับ gateway เอง ไม่ต้องแก้ WIFI_CHANNEL
//     ต้องมี node/secrets.h (WIFI_SSID, WIFI_PASS, OTA_PASSWORD) ถ้าไม่มี/ต่อไม่ติด → กลับไปใช้ WIFI_CHANNEL แบบเดิม
// 0 = ปิด (ไม่ต่อ WiFi เลย ESP-NOW อย่างเดียว) ใช้ตอนเดโมด้วยแบตถ้าไฟตกบ่อย
// PlatformIO: ใส่ -DNODE_OTA=0 ใน build_flags ของ env:node ก็ได้
#ifndef NODE_OTA
#define NODE_OTA 1
#endif
#if NODE_OTA
#include <ArduinoOTA.h>
#include <ESPmDNS.h>
#include "ota_debug.h"     // log ช่วยหาสาเหตุ OTA ล้ม (คำสั่ง Serial: o, P<ip>:<port>)
#endif
#ifndef OTA_HOSTNAME
#define OTA_HOSTNAME "smartcoaster-node1"
#endif
const uint32_t WIFI_JOIN_TIMEOUT_MS = 20000;    // รอต่อ WiFi ตอนบูตนานสุดเท่านี้ ไม่ติด = ทำงานแบบเดิม (5 ธ.ค.: 10 → 20 วิ hotspot iPhone ต่อช้า)
const uint32_t WIFI_RETRY_MS = 5UL * 60 * 1000;  // 5 ธ.ค.: บูตแล้วต่อไม่ติด → ลองใหม่เองทุก 5 นาที (ไม่ต้องรีบูต) ระหว่างลอง ESP-NOW อาจพลาด ~20 วิ ค่าเก็บในคิว
volatile uint16_t wifiLastReason = 0;            // เหตุที่ต่อไม่ติดล่าสุด (จาก driver)
bool otaReady = false;                          // true = ต่อ WiFi ได้และ OTA พร้อม
uint8_t espnowChannel = WIFI_CHANNEL;           // ช่องที่ใช้จริง (ต่อ WiFi ได้ = ช่องของ router)
// ===================================================================

// เลขประจำ node, ขา HX711 / HC-SR04 และรอบการส่งข้อมูล (ทุก 5 วินาที)
const uint8_t NODE_ID = 1;
const int HX_DT = 19, HX_SCK = 18, TRIG = 25, ECHO = 26;
const uint32_t SEND_EVERY_MS = 5000;

// ===== ดีบักตอนใช้แบต (ไม่มี Serial ให้ดู) =====
// LED บนบอร์ด (GPIO2 สีน้ำเงิน) บอกสถานะ:
//   เปิดเครื่อง        = กะพริบเร็ว 3 ครั้ง  (ถ้าเห็น 3 ครั้งซ้ำทุกไม่กี่วินาที = บอร์ดรีเซ็ตวน = ไฟตก)
//   เปิดวิทยุผ่าน       = กะพริบช้า 2 ครั้ง
//   ส่งแล้ว gateway ตอบ = กะพริบ 1 ครั้ง (0.15 วิ) ทุก 5 วิ
//   ส่งไม่ถึง/ไม่มี ACK  = ติดค้าง 1 วิ ทุก 5 วิ
// สถิติจดลง flash (NVS) แล้วเสียบ USB เปิด Serial Monitor ดูทีหลังได้ (พิมพ์ตอนบูต)
const int      STATUS_LED   = 2;
const uint32_t SAVE_EVERY_MS = 30000;
// ลดกำลังส่ง = ลดกระแสพุ่งตอนส่ง ช่วยให้ LDO จ่ายทัน วางบนโต๊ะห่าง gateway ไม่กี่เมตรพอ
// หน่วย 0.25 dBm: 34 = 8.5 dBm (ค่าเดิมของ ESP32 = 80 = 20 dBm)  ใส่ 0 = ไม่ลด
const int8_t   TX_POWER_QDBM = 34;

// ===== ลดไฟตก (brownout) ตอนใช้แบต =====
// CPU 80 MHz ยังใช้ WiFi/ESP-NOW ได้ กินไฟน้อยกว่า 240 MHz ราว 20-30 mA
const uint32_t CPU_MHZ = 80;
// รอให้ตัวเก็บประจุ/MT3608 นิ่งก่อนเปิดวิทยุ (ตอนเปิด WiFi กระแสพุ่งสูงสุด)
// ถ้ารอบก่อนรีเซ็ตเพราะไฟตก จะรอนานขึ้นเป็น RADIO_DELAY_AFTER_BROWNOUT_MS
const uint32_t RADIO_DELAY_MS = 500;
const uint32_t RADIO_DELAY_AFTER_BROWNOUT_MS = 3000;
// 1 = ปิดตัวตรวจไฟตก (ทางเลือกสุดท้าย ใช้ตอนเดโมถ้ายังรีเซ็ตวน)
//     ข้อเสีย: ถ้าไฟตกจริง บอร์ดอาจค้างหรือทำงานเพี้ยนแทนที่จะรีเซ็ต และค่าที่จดลง flash อาจเสีย
#ifndef DISABLE_BROWNOUT
#define DISABLE_BROWNOUT 0
#endif
Preferences dbg;
uint32_t noAckRounds = 0;
bool lastResetBrownout = false;

// ===== 5 ธ.ค.: รันยาวบน powerbank ไม่มีคอมเสียบ =====
// สุขภาพ node ส่งไป gateway ทุก 5 นาที (NodeDiag) → dashboard /status/node1 ดูได้ว่า brownout/watchdog/รีบูตกี่ครั้ง
const uint32_t DIAG_EVERY_MS     = 5UL * 60 * 1000;
const uint32_t DIAG_FIRST_MS     = 20000;              // ส่งครั้งแรกหลังบูต 20 วิ (รู้ทันทีว่าบูตเพราะอะไร)
// ไม่ได้ ACK นานเท่านี้ → รีบูตตัวเอง (ต่อ Wi-Fi ใหม่ = หาช่องของ router/gateway ใหม่ เผื่อ router เปลี่ยนช่อง)
// ถ้ารอบก่อนก็รีบูตเพราะเหตุนี้ (gateway อาจดับอยู่) รอนานขึ้นเป็น 30 นาที ไม่รีบูตวน
const uint32_t NOACK_RESTART_MS       = 10UL * 60 * 1000;
const uint32_t NOACK_RESTART_AGAIN_MS = 30UL * 60 * 1000;
uint32_t lastAckMs = 0;          // millis() ที่ได้ ACK ล่าสุด (0 = ยังไม่เคย นับจากบูต)
uint8_t  bootReason = 0, prevStage = 0, selfRst = 0;
uint32_t prevUpS = 0, bootsTotal = 0;
uint16_t brownTotal = 0, wdtTotal = 0, panicTotal = 0, noackRstTotal = 0;

// จดว่าบูตไปถึงขั้นไหนแล้ว ถ้ารีเซ็ตกลางทาง จะรู้ว่าตายตอนไหน
// 1 = กำลังเปิด WiFi  2 = เปิด ESP-NOW ได้แล้ว  3 = ส่งรอบแรกเสร็จ
void markStage(uint8_t st) { dbg.putUChar("stage", st); }
const char *stageText(uint8_t st) {
  switch (st) {
    case 1: return "1 = ตายตอนเปิด WiFi (กระแสพุ่งตอนเริ่มวิทยุ)";
    case 2: return "2 = เปิด ESP-NOW ได้ แต่ตายก่อนส่งรอบแรกเสร็จ";
    case 3: return "3 = ส่งได้อย่างน้อย 1 รอบ";
    default: return "0 = ตายก่อนถึงขั้นเปิด WiFi";
  }
}

// ===== E4: ACK + คิวส่งซ้ำ =====
// ทุกค่าที่วัดเข้าคิวก่อน แล้วส่งจากหัวคิว (เก่าสุดก่อน) รอ AckMsg จาก gateway
// ไม่ได้ ACK ภายใน ACK_TIMEOUT_MS = เก็บไว้ส่งรอบหน้า (gateway ดับ/อยู่ไกล ข้อมูลไม่หาย)
// คิวเต็ม = ทิ้งค่าที่เก่าที่สุด
const uint32_t ACK_TIMEOUT_MS = 250;
const int      QUEUE_MAX      = 60;     // 60 ค่า × 5 วิ = เก็บได้ 5 นาที
const int      SEND_PER_ROUND = 6;      // รอบหนึ่งส่งค้างได้สูงสุดกี่ค่า (ไล่คิวทัน)

struct Pending { NodeMsg msg; uint32_t takenMs; };
Pending queue_[QUEUE_MAX];
int qHead = 0, qCount = 0;
uint16_t bootId;
uint32_t seq = 0;
uint32_t ackedCount = 0, retryCount = 0, droppedCount = 0, macFailCount = 0;
volatile uint32_t lastAckSeq = 0;
volatile bool ackReceived = false;
// T08: เวลาไป-กลับ node → gateway → ACK (ms) วัดเฉพาะครั้งที่ได้ ACK  ใช้ดู latency ช่วง ESP-NOW
uint32_t rttLast = 0, rttMin = UINT32_MAX, rttMax = 0, rttN = 0;
uint64_t rttSum = 0;
// ===============================

// ตัวอ่าน load cell (ไม่สร้างถ้าใช้โหมดจำลองน้ำหนัก)
#if !MOCK_WEIGHT
HX711 scale;
#endif

// callback หลังส่ง ESP-NOW: นับรอบที่ส่งไม่สำเร็จ (ESP32 core 3.3+ ใช้ signature ใหม่)
#if ESP_ARDUINO_VERSION >= ESP_ARDUINO_VERSION_VAL(3, 3, 0)
void onSent(const wifi_tx_info_t *info, esp_now_send_status_t status) {
#else
void onSent(const uint8_t *mac, esp_now_send_status_t status) {
#endif
  if (status != ESP_NOW_SEND_SUCCESS) macFailCount++;
}

// gateway ตอบ AckMsg กลับมา
void onRecv(const esp_now_recv_info_t *info, const uint8_t *data, int len) {
  if (len != sizeof(AckMsg)) return;
  const AckMsg *a = (const AckMsg *)data;
  if (a->version != MSG_VERSION || a->type != MSG_ACK || a->node_id != NODE_ID || a->boot_id != bootId) return;
  lastAckSeq = a->seq;
  ackReceived = true;
}

// วัดระยะด้วย HC-SR04: ยิงพัลส์ 10 µs แล้วจับเวลา echo → แปลงเป็น cm (-1 = ไม่มีเสียงสะท้อน)
float readCm() {
  // เคลียร์ขา TRIG แล้วส่งพัลส์ HIGH 10 µs
  digitalWrite(TRIG, LOW);  delayMicroseconds(2);
  digitalWrite(TRIG, HIGH); delayMicroseconds(10);
  digitalWrite(TRIG, LOW);
  // รอ echo สูงสุด 30 ms (~5 m)
  unsigned long us = pulseIn(ECHO, HIGH, 30000);
  // ความเร็วเสียง 0.0343 cm/µs หาร 2 เพราะเป็นระยะไป-กลับ
  return us == 0 ? -1 : us * 0.0343f / 2.0f;
}

#if MOCK_WEIGHT
// น้ำหนักจำลอง: เริ่มแก้วเต็ม จิบลดทีละ MOCK_SIP_G ทุก MOCK_SIP_EVERY_MS
// คำสั่งทาง Serial Monitor (ส่งทีละบรรทัด):
//   d = จิบ 1 ครั้ง   r = เติมน้ำเต็มแก้ว   l = ยกแก้วออก (0 g)
//   p = วางแก้วกลับ   w<เลข> = ตั้งน้ำหนักเอง เช่น w280
float mockWeight = MOCK_FULL_G;   // น้ำหนักแก้วตอนวางอยู่
bool  mockLifted = false;         // true = ยกแก้วออก แท่นอ่านได้ 0 g
uint32_t mockLastSip = 0;

void mockSip() {
  mockWeight -= MOCK_SIP_G;
  if (mockWeight < MOCK_EMPTY_G) mockWeight = MOCK_FULL_G;   // หมดแก้ว → เติมใหม่
  Serial.printf("[MOCK] sip -> %.0f g\n", mockWeight);
}

// รับคำสั่งทาง Serial สำหรับโหมดจำลอง: d=จิบ c=ล้างสถิติ r=เติม l=ยกแก้ว p=วางแก้ว wXXX=ตั้งน้ำหนัก
void mockHandleSerial() {
  static String line;
  while (Serial.available()) {
    // สะสมตัวอักษรจนเจอขึ้นบรรทัดใหม่ แล้วค่อยแปลความหมาย
    char c = Serial.read();
    if (c != '\n' && c != '\r') { line += c; continue; }
    line.trim();
    if (line == "d")      { mockSip(); }
    else if (line == "c") { dbg.clear(); Serial.println("ล้างสถิติ debug แล้ว"); }
    else if (line == "r") { mockWeight = MOCK_FULL_G; Serial.println("[MOCK] refill"); }
    else if (line == "l") { mockLifted = true;  Serial.println("[MOCK] cup lifted"); }
    else if (line == "p") { mockLifted = false; Serial.println("[MOCK] cup placed"); }
// คำสั่งดูสถานะ OTA (o) และทดสอบต่อ TCP ไปที่คอม (P<host:port>)
#if NODE_OTA
    else if (line == "o") { otaDbgPrintStatus(OTA_HOSTNAME); }
    else if (line.startsWith("P")) { otaDbgProbe(line.substring(1)); }
#endif
    // wXXX = ตั้งน้ำหนักจำลองเป็น XXX กรัม
    else if (line.startsWith("w") && line.length() > 1) {
      mockWeight = line.substring(1).toFloat();
      mockLifted = false;
      Serial.printf("[MOCK] weight = %.0f g\n", mockWeight);
    }
    line = "";
  }
}

float readWeight() {
  if (MOCK_SIP_EVERY_MS && !mockLifted && millis() - mockLastSip >= MOCK_SIP_EVERY_MS) {
    mockLastSip = millis();
    mockSip();
  }
  if (mockLifted) return 0.0f;
  return mockWeight + random(-20, 21) / 10.0f;   // ใส่ noise ±2 g ให้ดูเหมือนค่าจริง
}
#else
// ===== จุดศูนย์ (tare) จำไว้ใน flash =====
// เดิม tare ทุกครั้งที่บูต ถ้า node รีบูต (ไฟตก/ถอดปลั๊ก) ตอนแก้ววางอยู่ น้ำหนักแก้วจะกลายเป็น 0
// ยกแก้วออกได้ค่าติดลบ gateway เลยมองว่า "ไม่มีแก้ว" ตลอด และไม่เห็นการดื่ม
// ตอนนี้ tare ครั้งแรกครั้งเดียวแล้วจำ offset ไว้ บูตครั้งต่อไปใช้ค่าเดิม
// ถ้าอ่านได้ติดลบชัด ๆ (< NEG_RETARE_G) ติดกัน 3 ครั้ง = จุดศูนย์ผิด (เคย tare ตอนมีแก้ว) → tare ใหม่เอง
// tare ใหม่เองจาก Serial: พิมพ์ t (ยกแก้วออกก่อน)
Preferences scalePrefs;
const float NEG_RETARE_G = -40;
int negCount = 0;

// อ่าน HX711 ดิบ n ครั้ง แล้วเอา "ค่ากลาง" (median) ไม่ใช่ค่าเฉลี่ย
// log 8 ธ.ค. เจอน้ำหนักกระโดดเป็นขั้นละ ~377 g (เช่น 320 → 702 → 1079 → 1832, 346 → -412)
// 377 g × CAL_FACTOR 1113 ≈ 2^21 / 5 = บิตที่ 21 ของ "หนึ่งใน 5 ค่า" ที่ get_units(5) เอามาเฉลี่ยอ่านผิด
// (สัญญาณ DT/SCK สะดุด สายหลวม/ไฟกระเพื่อม) ค่าเฉลี่ยเลยพังทั้งก้อน แต่ median ตัดค่าที่ผิดทิ้งได้
bool readRawMedian(int n, long &out) {
  long v[15];
  if (n > 15) n = 15;
  int got = 0;
  for (int i = 0; i < n; i++) {
    if (!scale.wait_ready_timeout(200)) break;
    v[got++] = scale.read();
  }
  if (got < 3) return false;
  for (int i = 1; i < got; i++) {            // insertion sort (มีไม่กี่ค่า)
    long k = v[i]; int j = i - 1;
    while (j >= 0 && v[j] > k) { v[j + 1] = v[j]; j--; }
    v[j + 1] = k;
  }
  out = v[got / 2];
  return true;
}

float readUnitsMedian(int n) {
  long raw;
  if (!readRawMedian(n, raw)) return NAN;
  return (float)(raw - scale.get_offset()) / scale.get_scale();
}

// ตั้งศูนย์ตาชั่งใหม่ แล้วเก็บ offset ลง flash ให้ใช้ต่อหลังรีบูต
void retare(const char *why) {
  if (!scale.wait_ready_timeout(1000)) return;
  long raw;
  if (!readRawMedian(15, raw)) return;
  scale.set_offset(raw);              // เดิม tare(20) ใช้ค่าเฉลี่ย ถ้ามีค่าอ่านเพี้ยนติดมา จุดศูนย์จะเพี้ยนตาม
  scalePrefs.putLong("offset", scale.get_offset());
  negCount = 0;
  Serial.printf("[SCALE] tare ใหม่ (%s) offset=%ld บันทึกแล้ว\n", why, (long)scale.get_offset());
}

float readWeight() {
  if (!scale.wait_ready_timeout(500)) return NAN;  // HX711 ไม่ตอบ ส่ง NaN แทนการค้าง
  float w = readUnitsMedian(7);
  if (!isfinite(w) || w > 5000 || w < -5000) return NAN;   // ค่าหลุดโลก (สายหลวม/HX711 อ่านผิด) ไม่ส่ง
  if (w < NEG_RETARE_G) {
    if (++negCount >= 3) { retare("ค่าติดลบ แท่นว่างอยู่"); w = readUnitsMedian(7); }
  } else {
    negCount = 0;
  }
  return w;
}
#endif

// แปลงสาเหตุการรีเซ็ตเป็นข้อความอ่านง่าย (ใช้หาว่าไฟตกหรือโปรแกรมค้าง)
const char *resetText(esp_reset_reason_t r) {
  switch (r) {
    case ESP_RST_POWERON:  return "POWERON (เพิ่งจ่ายไฟ)";
    case ESP_RST_BROWNOUT: return "BROWNOUT (ไฟตก!)";
    case ESP_RST_EXT:      return "EXT (ปุ่ม EN / เปิด Serial)";
    case ESP_RST_SW:       return "SW";
    case ESP_RST_PANIC:    return "PANIC (โปรแกรมล่ม)";
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT:      return "WATCHDOG (ค้าง)";
    case ESP_RST_DEEPSLEEP:return "DEEPSLEEP";
    default:               return "อื่นๆ";
  }
}

// กะพริบ LED สถานะ n ครั้ง ตามเวลาเปิด/ปิดที่กำหนด
void blink(int n, int onMs, int offMs) {
  for (int i = 0; i < n; i++) {
    digitalWrite(STATUS_LED, HIGH); delay(onMs);
    digitalWrite(STATUS_LED, LOW);  delay(offMs);
  }
}

// อ่านสถิติรอบก่อน (เช่นรอบที่รันจากแบต) แล้วนับรอบใหม่
void debugBoot() {
  esp_reset_reason_t reason = esp_reset_reason();
  dbg.begin("nodedbg", false);
  uint32_t boots  = dbg.getUInt("boots", 0) + 1;
  uint32_t brown  = dbg.getUInt("brown", 0) + (reason == ESP_RST_BROWNOUT ? 1 : 0);
  uint32_t panics = dbg.getUInt("panic", 0) + (reason == ESP_RST_PANIC ? 1 : 0);
  bool wdtReset = (reason == ESP_RST_TASK_WDT || reason == ESP_RST_INT_WDT || reason == ESP_RST_WDT);
  uint32_t wdts   = dbg.getUInt("wdt", 0) + (wdtReset ? 1 : 0);
  Serial.println();
  Serial.println("===== node debug (สถิติจาก flash) =====");
  Serial.printf("รีเซ็ตครั้งนี้เพราะ: %s\n", resetText(reason));
  Serial.printf("รอบก่อนไปถึงขั้น: %s\n", stageText(dbg.getUChar("stage", 0)));
  Serial.printf("รอบก่อน: รันได้ %lu s, acked=%lu, ส่งไม่ถึง=%lu รอบ\n",
                (unsigned long)dbg.getUInt("upS", 0), (unsigned long)dbg.getUInt("acked", 0),
                (unsigned long)dbg.getUInt("noAck", 0));
  Serial.printf("สะสม: บูต %lu ครั้ง, BROWNOUT %lu ครั้ง, PANIC %lu ครั้ง, WATCHDOG %lu ครั้ง  (ส่ง c ใน Serial = ล้าง)\n",
                (unsigned long)boots, (unsigned long)brown, (unsigned long)panics, (unsigned long)wdts);
  Serial.println("=======================================");
  // 5 ธ.ค.: เก็บไว้ส่งใน NodeDiag
  bootReason = (uint8_t)reason;
  prevStage  = dbg.getUChar("stage", 0);
  prevUpS    = dbg.getUInt("upS", 0);
  selfRst    = dbg.getUChar("selfRst", 0);
  noackRstTotal = (uint16_t)dbg.getUInt("noackRst", 0);
  bootsTotal = boots; brownTotal = (uint16_t)brown; wdtTotal = (uint16_t)wdts; panicTotal = (uint16_t)panics;
  if (selfRst) Serial.println("รอบก่อน: รีบูตตัวเองเพราะไม่ได้ ACK จาก gateway นาน");
  dbg.putUChar("selfRst", 0);
  dbg.putUInt("boots", boots);
  dbg.putUInt("brown", brown);
  dbg.putUInt("panic", panics);
  dbg.putUInt("wdt", wdts);
  dbg.putUInt("upS", 0);
  dbg.putUInt("acked", 0);
  dbg.putUInt("noAck", 0);
  dbg.putUChar("stage", 0);
  lastResetBrownout = (reason == ESP_RST_BROWNOUT);
}

// บันทึก uptime และสถิติการส่งลง flash ทุก SAVE_EVERY_MS (ดูย้อนหลังได้หลังรีเซ็ต)
void debugSave() {
  static uint32_t lastSave = 0;
  if (millis() - lastSave < SAVE_EVERY_MS) return;
  lastSave = millis();
  dbg.putUInt("upS", millis() / 1000);
  dbg.putUInt("acked", ackedCount);
  dbg.putUInt("noAck", noAckRounds);
}

// ---------- E6: WiFi + OTA ----------
void onWifiDisconnected(arduino_event_id_t, arduino_event_info_t info) { wifiLastReason = info.wifi_sta_disconnected.reason; }
// ต่อ WiFi เดียวกับ gateway (ไม่ต่อ = คืน false แล้วใช้ WIFI_CHANNEL แบบเดิม)
bool wifiJoin() {
#if NODE_OTA && defined(WIFI_SSID) && defined(OTA_PASSWORD)
  if (strlen(OTA_PASSWORD) == 0) {
    Serial.println("[OTA] ปิดอยู่: OTA_PASSWORD ว่างใน node/secrets.h → ใช้ ESP-NOW อย่างเดียว");
    return false;
  }
  WiFi.setHostname(OTA_HOSTNAME);
  esp_wifi_set_max_tx_power(80);   // 5 ธ.ค.: ตอนต่อใช้กำลังส่งเต็ม (8.5 dBm อาจไม่พอให้ hotspot ตอบ) ต่อเสร็จค่อยลด
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.printf("[WiFi] ต่อ \"%s\"", WIFI_SSID);
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < WIFI_JOIN_TIMEOUT_MS) { delay(250); Serial.print('.'); }
  if (WiFi.status() != WL_CONNECTED) {
    Serial.printf("\n[WiFi] ต่อไม่ติด (status %d, เหตุ %u %s)\n", (int)WiFi.status(), wifiLastReason,
                  WiFi.disconnectReasonName((wifi_err_reason_t)wifiLastReason));
    Serial.println("[WiFi] เช็ค: iPhone เปิด Maximize Compatibility + เปิดหน้า Personal Hotspot ค้างไว้, SSID/รหัสใน node/secrets.h");
    Serial.printf("[WiFi] → ไม่มี OTA ตอนนี้ ใช้ช่อง %d แบบเดิม จะลองต่อใหม่เองทุก %lu นาที\n", WIFI_CHANNEL,
                  (unsigned long)(WIFI_RETRY_MS / 60000));
    if (TX_POWER_QDBM > 0) esp_wifi_set_max_tx_power(TX_POWER_QDBM);
    WiFi.disconnect(false, false);   // หยุดสแกนหา router ไม่งั้นวิทยุกระโดดช่อง ESP-NOW หลุด
    WiFi.setAutoReconnect(false);
    return false;
  }
  WiFi.setAutoReconnect(true);
  espnowChannel = WiFi.channel();
  if (TX_POWER_QDBM > 0) esp_wifi_set_max_tx_power(TX_POWER_QDBM);   // ตั้งซ้ำหลังต่อ เผื่อ driver รีเซ็ตค่า
  Serial.printf("\n[WiFi] OK IP=%s ช่อง %d (ต้องตรงกับที่ gateway พิมพ์)\n",
                WiFi.localIP().toString().c_str(), espnowChannel);
  if (espnowChannel != WIFI_CHANNEL)
    Serial.printf("[WiFi] หมายเหตุ: ช่องจริง %d ไม่ตรง WIFI_CHANNEL=%d ใช้ช่องจริงแทนแล้ว\n", espnowChannel, WIFI_CHANNEL);
  return true;
#else
  Serial.println(NODE_OTA ? "[OTA] ปิดอยู่: ยังไม่มี node/secrets.h (คัดลอกจาก secrets.example.h) → ใช้ ESP-NOW อย่างเดียว"
                          : "[OTA] ปิดด้วย NODE_OTA=0 → ใช้ ESP-NOW อย่างเดียว");
  return false;
#endif
}

#if NODE_OTA
void otaSetup() {
#ifdef OTA_PASSWORD
  ArduinoOTA.setHostname(OTA_HOSTNAME);
  ArduinoOTA.setPassword(OTA_PASSWORD);
  ArduinoOTA.setRebootOnSuccess(true);
  ArduinoOTA.onStart([]() {
    // อัปโหลดกินเวลา 20-40 วิ อยู่ใน handle() ทั้งก้อน → ปิด watchdog ของ loop ก่อน ไม่งั้นรีเซ็ตกลางทาง
    disableLoopWDT();
    digitalWrite(STATUS_LED, HIGH);   // ไฟค้างตลอดระหว่างรับ firmware
    Serial.println("[OTA] เริ่มรับ firmware ใหม่ (หยุดส่งข้อมูลชั่วคราว ค่าที่ค้างในคิวหายตอนรีบูต)");
    otaDbgOnStart();
  });
  ArduinoOTA.onProgress([](unsigned int done, unsigned int total) {
    static int lastPct = -1;
    int pct = total ? (int)(done * 100UL / total) : 0;
    if (pct / 10 != lastPct / 10) { lastPct = pct; Serial.printf("[OTA] %d%%\n", pct); }
  });
  ArduinoOTA.onEnd([]() { Serial.println("[OTA] เสร็จ 100% → รีบูตเข้าโค้ดใหม่"); });
  ArduinoOTA.onError([](ota_error_t e) {
    const char *why = e == OTA_AUTH_ERROR    ? "รหัสผ่านผิด" :
                      e == OTA_BEGIN_ERROR   ? "เริ่มไม่ได้ (เช็ค Partition Scheme ต้องมี OTA)" :
                      e == OTA_CONNECT_ERROR ? "ต่อกับคอมไม่ได้" :
                      e == OTA_RECEIVE_ERROR ? "รับข้อมูลขาด (WiFi ไม่นิ่ง/ไฟตก)" :
                      e == OTA_END_ERROR     ? "ตรวจ firmware ไม่ผ่าน" : "ไม่ทราบสาเหตุ";
    Serial.printf("[OTA] ล้มเหลว: %s (code %d) — ทำงานต่อด้วยโค้ดเดิม\n", why, (int)e);
    otaDbgOnError((int)e);
    digitalWrite(STATUS_LED, LOW);
    enableLoopWDT();
  });
  ArduinoOTA.begin();
  otaReady = true;
  Serial.printf("[OTA] พร้อม: เลือก Port \"%s at %s\" ใน Arduino IDE\n",
                OTA_HOSTNAME, WiFi.localIP().toString().c_str());
#endif
}
#endif

void setup() {
#if DISABLE_BROWNOUT
  WRITE_PERI_REG(RTC_CNTL_BROWN_OUT_REG, 0);   // ปิดตัวตรวจไฟตก (ดูคำเตือนด้านบน)
#endif
  setCpuFrequencyMhz(CPU_MHZ);
  Serial.begin(115200);
  pinMode(STATUS_LED, OUTPUT);
  delay(300);
  debugBoot();
#if NODE_OTA
  otaDbgBootInfo("node");   // partition มีที่ให้ OTA ไหม
#endif
  blink(3, 80, 120);
  pinMode(TRIG, OUTPUT); pinMode(ECHO, INPUT);
#if MOCK_WEIGHT
  randomSeed(esp_random());
  mockLastSip = millis();
  Serial.println("*** MOCK_WEIGHT = 1: ไม่ใช้ HX711, น้ำหนักเป็นค่าจำลอง ***");
  Serial.println("Serial: d=จิบ r=เติม l=ยกแก้ว p=วางแก้ว w280=ตั้งน้ำหนัก");
#else
  scale.begin(HX_DT, HX_SCK);
  scale.set_scale(CAL_FACTOR);
  delay(2000);
  scalePrefs.begin("scale", false);
  if (!scale.wait_ready_timeout(2000)) Serial.println("HX711 not responding (เช็คสาย DT/SCK/VCC) -> weight = NaN");
  else if (scalePrefs.isKey("offset")) {
    scale.set_offset(scalePrefs.getLong("offset"));
    Serial.printf("[SCALE] ใช้จุดศูนย์เดิมจาก flash offset=%ld (พิมพ์ t เพื่อ tare ใหม่)\n", (long)scale.get_offset());
  } else retare("บูตครั้งแรก");
#endif

  uint32_t radioDelay = lastResetBrownout ? RADIO_DELAY_AFTER_BROWNOUT_MS : RADIO_DELAY_MS;
  Serial.printf("CPU %lu MHz, รอ %lu ms ก่อนเปิดวิทยุ%s\n", (unsigned long)getCpuFrequencyMhz(),
                (unsigned long)radioDelay, DISABLE_BROWNOUT ? " (ปิดตัวตรวจไฟตก)" : "");
  delay(radioDelay);
  markStage(1);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.onEvent(onWifiDisconnected, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
  if (TX_POWER_QDBM > 0) esp_wifi_set_max_tx_power(TX_POWER_QDBM);
  bool wifiJoined = wifiJoin();
  if (!wifiJoined) esp_wifi_set_channel(WIFI_CHANNEL, WIFI_SECOND_CHAN_NONE);
  if (esp_now_init() != ESP_OK) {
    Serial.println("ESP-NOW init FAILED");
    while (true) blink(10, 50, 50);          // กะพริบรัวไม่หยุด = ESP-NOW เริ่มไม่ได้
  }
  esp_now_register_send_cb(onSent);
  esp_now_register_recv_cb(onRecv);

  esp_now_peer_info_t peer = {};
  memcpy(peer.peer_addr, GATEWAY_MAC, 6);
  peer.channel = wifiJoined ? 0 : WIFI_CHANNEL;   // 0 = ตามช่องของ WiFi ที่ต่ออยู่
  peer.ifidx = WIFI_IF_STA;
  peer.encrypt = false;
  if (esp_now_add_peer(&peer) != ESP_OK) Serial.println("add peer FAILED");
  bootId = (uint16_t)esp_random();
  markStage(2);
  blink(2, 300, 200);                         // กะพริบช้า 2 ครั้ง = เปิดวิทยุผ่านแล้ว
  // watchdog: ถ้า loop() ค้างเกิน ~5 วิ (เช่นไฟตกจนชิปเพี้ยนแต่ไม่รีเซ็ต) ให้รีเซ็ตตัวเองแล้วเริ่มใหม่
  // บูตครั้งถัดไปจะขึ้นว่า "WATCHDOG (ค้าง)" ใน node debug
  enableLoopWDT();
#if NODE_OTA
  if (wifiJoined) otaSetup();
#endif
  Serial.printf("Node %d ready on channel %d (boot_id=%u)%s\n", NODE_ID, espnowChannel, bootId,
                otaReady ? "  OTA on" : "");
}

// ---------- คิว ----------
void enqueue(const NodeMsg &m) {
  if (qCount == QUEUE_MAX) {                 // เต็ม → ทิ้งเก่าสุด
    qHead = (qHead + 1) % QUEUE_MAX;
    qCount--;
    droppedCount++;
  }
  Pending &p = queue_[(qHead + qCount) % QUEUE_MAX];
  p.msg = m;
  p.takenMs = millis();
  qCount++;
}

// ส่งหัวคิวแล้วรอ ACK  คืน true ถ้า gateway ตอบรับ
// 5 ธ.ค.: ส่งสุขภาพ node (ไม่รอ ACK หายก็ส่งใหม่รอบหน้า)
void sendDiag() {
  NodeDiag d = {};
  d.version = MSG_VERSION;
  d.type = MSG_DIAG;
  d.node_id = NODE_ID;
  d.boot_id = bootId;
  d.up_s = millis() / 1000;
  d.prev_up_s = prevUpS;
  d.boots = bootsTotal;
  d.brownouts = brownTotal;
  d.wdts = wdtTotal;
  d.panics = panicTotal;
  d.noack_rsts = noackRstTotal;
  d.reset_reason = bootReason;
  d.self_rst = selfRst;
  d.prev_stage = prevStage;
  d.channel = espnowChannel;
  d.wifi_ok = WiFi.status() == WL_CONNECTED;
  d.queued = (uint8_t)min(qCount, 255);
  d.acked = ackedCount;
  d.retried = retryCount;
  d.dropped = droppedCount;
  d.mac_fail = macFailCount;
  d.noack_rounds = noAckRounds;
  d.since_ack_s = (millis() - lastAckMs) / 1000;
  d.heap = ESP.getFreeHeap();
  esp_now_send(GATEWAY_MAC, (uint8_t *)&d, sizeof(d));
}

// 5 ธ.ค.: ไม่ได้ ACK นาน → รีบูต (จดเหตุผลใน NVS แล้วส่งให้ gateway หลังบูต)
void noAckWatch() {
  uint32_t limit = selfRst ? NOACK_RESTART_AGAIN_MS : NOACK_RESTART_MS;
  if (millis() - lastAckMs < limit) return;
  Serial.printf("[NODE] ไม่ได้ ACK จาก gateway %lu นาที → รีบูตเพื่อต่อ Wi-Fi/หาช่องใหม่\n",
                (unsigned long)((millis() - lastAckMs) / 60000));
  dbg.putUInt("upS", millis() / 1000);
  dbg.putUInt("acked", ackedCount);
  dbg.putUInt("noAck", noAckRounds);
  dbg.putUChar("selfRst", 1);
  dbg.putUInt("noackRst", noackRstTotal + 1);
  delay(100);
  ESP.restart();
}

bool sendHeadAndWaitAck() {
  Pending &p = queue_[qHead];
  p.msg.age_ms = millis() - p.takenMs;
  p.msg.queued = (uint8_t)min(qCount - 1, 255);
  ackReceived = false;
  if (esp_now_send(GATEWAY_MAC, (uint8_t *)&p.msg, sizeof(NodeMsg)) != ESP_OK) return false;
  uint32_t t0 = millis();
  while (millis() - t0 < ACK_TIMEOUT_MS) {
    if (ackReceived && lastAckSeq == p.msg.seq) {
      lastAckMs = millis();
      rttLast = millis() - t0;             // T08: รอ ACK นานเท่าไร
      rttN++; rttSum += rttLast;
      if (rttLast < rttMin) rttMin = rttLast;
      if (rttLast > rttMax) rttMax = rttLast;
      return true;
    }
    delay(2);
  }
  return false;
}

void flushQueue() {
  for (int i = 0; i < SEND_PER_ROUND && qCount > 0; i++) {
    bool resend = queue_[qHead].msg.age_ms > 0;   // เคยส่งแล้วไม่ได้ ACK
    if (!sendHeadAndWaitAck()) return;        // gateway ไม่ตอบ เก็บไว้รอบหน้า
    if (resend) retryCount++;
    ackedCount++;
    qHead = (qHead + 1) % QUEUE_MAX;
    qCount--;
  }
}

// 5 ธ.ค.: บูตแล้วต่อ Wi-Fi ไม่ติด → ลองใหม่ทุก WIFI_RETRY_MS โดยไม่ต้องรีบูต (OTA จะขึ้นเองเมื่อต่อได้)
void wifiRetryTick() {
#if NODE_OTA && defined(WIFI_SSID) && defined(OTA_PASSWORD)
  static uint32_t lastTry = 0, startedMs = 0;
  static bool trying = false;
  if (otaReady || strlen(OTA_PASSWORD) == 0) return;
  if (!trying) {
    if (millis() - lastTry < WIFI_RETRY_MS) return;
    lastTry = millis();
    trying = true;
    startedMs = millis();
    Serial.println("[WiFi] ลองต่อ Wi-Fi ใหม่ (เบื้องหลัง)");
    esp_wifi_set_max_tx_power(80);
    WiFi.setAutoReconnect(true);
    WiFi.begin(WIFI_SSID, WIFI_PASS);
    return;
  }
  if (WiFi.status() == WL_CONNECTED) {
    trying = false;
    espnowChannel = WiFi.channel();
    if (TX_POWER_QDBM > 0) esp_wifi_set_max_tx_power(TX_POWER_QDBM);
    esp_now_peer_info_t peer = {};
    memcpy(peer.peer_addr, GATEWAY_MAC, 6);
    peer.channel = 0;                         // ตามช่องของ Wi-Fi ที่ต่ออยู่
    peer.ifidx = WIFI_IF_STA;
    peer.encrypt = false;
    esp_now_mod_peer(&peer);
    Serial.printf("[WiFi] ต่อได้แล้ว IP=%s ช่อง %d → เปิด OTA\n", WiFi.localIP().toString().c_str(), espnowChannel);
    otaSetup();
    return;
  }
  if (millis() - startedMs > WIFI_JOIN_TIMEOUT_MS) {
    trying = false;
    Serial.printf("[WiFi] ยังต่อไม่ติด (เหตุ %u %s) ลองใหม่ใน %lu นาที\n", wifiLastReason,
                  WiFi.disconnectReasonName((wifi_err_reason_t)wifiLastReason), (unsigned long)(WIFI_RETRY_MS / 60000));
    WiFi.setAutoReconnect(false);
    WiFi.disconnect(false, false);
    esp_wifi_set_channel(WIFI_CHANNEL, WIFI_SECOND_CHAN_NONE);   // กลับช่องเดิมให้ ESP-NOW
    if (TX_POWER_QDBM > 0) esp_wifi_set_max_tx_power(TX_POWER_QDBM);
  }
#endif
}

void loop() {
#if MOCK_WEIGHT
  mockHandleSerial();
#else
  while (Serial.available()) {
    char c = Serial.read();
    if (c == 'c') { dbg.clear(); Serial.println("ล้างสถิติ debug แล้ว"); }
    if (c == 't') retare("สั่งจาก Serial");
#if NODE_OTA
    otaDbgSerialCommand(c, OTA_HOSTNAME);   // o = สถานะ OTA, P<ip>:<port> = ทดสอบต่อเข้าคอม
#endif
  }
#endif
  debugSave();
#if NODE_OTA
  if (otaReady) { otaDbgNoteHandle(); otaDbgTick(OTA_HOSTNAME); }
  if (otaReady) ArduinoOTA.handle();   // เรียกทุกรอบ loop (บ่อยมาก เพราะ loop ส่วนใหญ่ return ทันที)
#endif
  noAckWatch();
  wifiRetryTick();
  static uint32_t lastDiag = 0;
  if (millis() >= DIAG_FIRST_MS && (lastDiag == 0 || millis() - lastDiag >= DIAG_EVERY_MS)) {
    lastDiag = millis() | 1;
    sendDiag();
  }
  static uint32_t last = 0;
  if (millis() - last < SEND_EVERY_MS) return;
  last = millis();

  NodeMsg msg = {};
  msg.version  = MSG_VERSION;
  msg.type     = MSG_DATA;
  msg.node_id  = NODE_ID;
  msg.boot_id  = bootId;
  msg.seq      = ++seq;
  msg.weight_g = readWeight();
  msg.dist_cm  = readCm();
  msg.batt_mv  = 0;
  enqueue(msg);
  uint32_t ackedBefore = ackedCount;
  flushQueue();
  if (seq == 1) markStage(3);
  if (ackedCount > ackedBefore) {
    blink(1, 150, 0);                       // gateway ตอบแล้ว
  } else {
    noAckRounds++;
    digitalWrite(STATUS_LED, HIGH); delay(1000); digitalWrite(STATUS_LED, LOW);  // ส่งไม่ถึง
  }

  Serial.printf("%sseq=%lu  w=%.1f g  d=%.1f cm  | acked=%lu resent=%lu queued=%d dropped=%lu macFail=%lu\n",
                MOCK_WEIGHT ? "[MOCK] " : "", msg.seq, msg.weight_g, msg.dist_cm,
                ackedCount, retryCount, qCount, droppedCount, macFailCount);
  // T08: RTT ESP-NOW (ส่ง → ได้ ACK) ล่าสุด และ mean/min/max ตั้งแต่บูต
  if (rttN) Serial.printf("[RTT] last=%lu ms  mean=%lu  min=%lu  max=%lu ms  (n=%lu)\n",
                          (unsigned long)rttLast, (unsigned long)(rttSum / rttN),
                          (unsigned long)rttMin, (unsigned long)rttMax, (unsigned long)rttN);
}
