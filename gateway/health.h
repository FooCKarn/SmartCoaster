// gateway/health.h — log ออนไลน์ + ข้อมูลไว้หาสาเหตุตอนไม่มีคอมเสียบ (5 ธ.ค. เทส 24 ชม. บน powerbank)
//
// gwLog("W", "...")  เรียกได้จากทุก task (ห้ามเรียกใน ISR)
//   1. พิมพ์ Serial
//   2. เข้าคิว logQueue → netTask ส่งขึ้น Firebase /logs/<เวลา>-g<n> (เน็ตล่ม = เก็บลงคิว flash เหมือน readings)
//   3. จดลง RTC RAM (RTC_NOINIT) 8 บรรทัดล่าสุด → รอดจากรีเซ็ตแบบ software / watchdog / panic / brownout
//      บูตรอบถัดไปส่งขึ้น /logs เป็น "ก่อนรีเซ็ต: ..." จึงรู้ว่าตายตอนทำอะไร (ไฟดับจริง/ถอดปลั๊ก RTC RAM หาย)
#pragma once
#include <Arduino.h>
#include <stdarg.h>
#include <esp_attr.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>

// ป้ายเวอร์ชัน firmware ที่ส่งขึ้น /status และ /logs
#define GW_FW_TAG "2026-12-05-hardening"

struct LogItem {
  uint32_t ms;        // millis() ตอนเกิด (netTask แปลงเป็นเวลาจริงตอนส่ง)
  char lvl;           // 'I' ข้อมูล / 'W' เตือน / 'E' ร้ายแรง
  char msg[150];      // ไทย 3 ไบต์/ตัว → ราว 50 ตัวอักษร ใช้ภาษาอังกฤษสั้น ๆ ปน
};
QueueHandle_t logQueue = nullptr;
volatile uint32_t logDropped = 0;
uint16_t gwBootNonce = 0;    // สุ่มทุกบูต ใช้แยกว่าแถวที่ยังไม่มีเวลาจริงมาจากบูตนี้หรือบูตก่อน

// ---------- RTC tail (รอดจาก soft reset) ----------
#define RTC_TAIL_N   8
#define RTC_TAIL_LEN 96
struct RtcTail {
  uint32_t magic;
  uint8_t head, count;
  char line[RTC_TAIL_N][RTC_TAIL_LEN];
};
RTC_NOINIT_ATTR RtcTail rtcTail;
const uint32_t RTC_TAIL_MAGIC = 0x5C0A57E2;
portMUX_TYPE rtcTailMux = portMUX_INITIALIZER_UNLOCKED;

// เพิ่มข้อความลงบัฟเฟอร์ใน RTC memory (รอดจากการรีเซ็ตแบบไม่ดับไฟ) ไว้ดูหลังบูต
void rtcTailAdd(const char *s) {
  char tmp[RTC_TAIL_LEN];
  snprintf(tmp, sizeof(tmp), "[%lus] %s", (unsigned long)(millis() / 1000), s);
  // ล็อกกัน task อื่นเขียนพร้อมกัน; ถ้าบัฟเฟอร์เสียหรือยังไม่เคยใช้ให้ล้างใหม่
  portENTER_CRITICAL(&rtcTailMux);
  if (rtcTail.magic != RTC_TAIL_MAGIC || rtcTail.head >= RTC_TAIL_N || rtcTail.count > RTC_TAIL_N) {
    memset(&rtcTail, 0, sizeof(rtcTail));
    rtcTail.magic = RTC_TAIL_MAGIC;
  }
  // เขียนบรรทัดใหม่ทับช่องเก่าสุดแบบวน
  memcpy(rtcTail.line[rtcTail.head], tmp, RTC_TAIL_LEN);
  rtcTail.line[rtcTail.head][RTC_TAIL_LEN - 1] = 0;
  rtcTail.head = (rtcTail.head + 1) % RTC_TAIL_N;
  if (rtcTail.count < RTC_TAIL_N) rtcTail.count++;
  portEXIT_CRITICAL(&rtcTailMux);
}

// เรียกครั้งเดียวใน setup() หลังสร้าง logQueue: เอาบรรทัดท้าย ๆ ของรอบก่อน (สูงสุด maxLines) ขึ้น /logs แล้วล้าง
void gwLogRaw(char lvl, const char *msg, bool toRtc);
void rtcTailReport(int maxLines) {
  if (rtcTail.magic != RTC_TAIL_MAGIC || rtcTail.count == 0 || rtcTail.count > RTC_TAIL_N || rtcTail.head >= RTC_TAIL_N) {
    memset(&rtcTail, 0, sizeof(rtcTail));
    rtcTail.magic = RTC_TAIL_MAGIC;
    return;                                        // ไฟดับจริง / บูตครั้งแรก: ไม่มีอะไรค้าง
  }
  int n = min((int)rtcTail.count, maxLines);
  for (int i = n; i >= 1; i--) {                   // เก่า → ใหม่
    int idx = (rtcTail.head - i + RTC_TAIL_N) % RTC_TAIL_N;
    char m[sizeof(LogItem::msg)];
    rtcTail.line[idx][RTC_TAIL_LEN - 1] = 0;
    snprintf(m, sizeof(m), "ก่อนรีเซ็ต %s", rtcTail.line[idx]);
    gwLogRaw('I', m, false);
  }
  memset(&rtcTail, 0, sizeof(rtcTail));
  rtcTail.magic = RTC_TAIL_MAGIC;
}

// พิมพ์ log ทาง Serial, เก็บลง RTC (ถ้าต้องการ) และใส่คิวรอส่งขึ้น Firebase /logs
void gwLogRaw(char lvl, const char *msg, bool toRtc) {
  Serial.printf("[LOG %c] %s\n", lvl, msg);
  if (toRtc) rtcTailAdd(msg);
  if (!logQueue) return;
  LogItem it;
  it.ms = millis();
  it.lvl = lvl;
  strlcpy(it.msg, msg, sizeof(it.msg));
  if (xQueueSend(logQueue, &it, 0) != pdTRUE) logDropped = logDropped + 1;
}

// log แบบ printf: จัดรูปข้อความแล้วส่งต่อให้ gwLogRaw
void gwLog(char lvl, const char *fmt, ...) {
  char m[sizeof(LogItem::msg)];
  va_list ap; va_start(ap, fmt); vsnprintf(m, sizeof(m), fmt, ap); va_end(ap);
  gwLogRaw(lvl, m, true);
}

// log แบบจำกัดความถี่: ข้อความ key เดิมไม่เกิน 1 ครั้งต่อ everyMs (กัน /logs ท่วมตอน error ซ้ำทุก 5 วิ)
struct LogLimiter {
  uint32_t lastMs = 0;
  uint32_t suppressed = 0;
  bool allow(uint32_t everyMs) {
    if (lastMs && millis() - lastMs < everyMs) { suppressed++; return false; }
    lastMs = millis() | 1;
    return true;
  }
};

// ---------- netTask watchdog ----------
// netTask อัปเดต netBeatMs ทุกรอบ + บอกว่ากำลังทำอะไร (netStage)
// loop() เช็คทุกวินาที ถ้าไม่ขยับเกิน NET_STUCK_MS = ค้าง (เช่น TLS handshake ไม่จบ) → จด log แล้วรีสตาร์ต
// (selfHeal อยู่ใน netTask เอง ถ้า netTask ค้าง selfHeal ก็ไม่ทำงาน จึงต้องมีตัวเฝ้าจากข้างนอก)
volatile uint32_t netBeatMs = 0;
const char *volatile netStage = "start";
inline void netBeat(const char *stage) { netStage = stage; netBeatMs = millis(); }
