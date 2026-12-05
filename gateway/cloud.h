// gateway/cloud.h — ส่งข้อมูลขึ้น Firebase RTDB + คิวเก็บลง flash ตอนเน็ตล่ม (E4)
// ใช้จาก netTask เท่านั้น (task เดียว ไม่ต้องล็อก)
#pragma once
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <LittleFS.h>
#include <sys/time.h>
#include "secrets.h"
#include "root_ca.h"
#include "firebase_auth.h"

#ifndef DB_AUTH
#define DB_AUTH ""        // แบบเก่า (database secret) ไม่แนะนำ ใช้ FB_EMAIL/FB_PASSWORD แทน
#endif

// ---------------- เวลา (NTP) ----------------
inline bool timeValid() { return time(nullptr) > 1700000000; }   // ได้เวลาจริงจาก NTP แล้ว
inline uint64_t epochMs() {
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  return (uint64_t)tv.tv_sec * 1000ULL + tv.tv_usec / 1000;
}

// ---------------- รายการรออัปโหลด ----------------
struct UpItem {
  char path[12];    // "readings" / "drinks" / "refills"
  char key[32];     // key เรียงตามเวลา เช่น 1763456789012-1-42  ("" = ให้ Firebase สร้างเอง)
  bool latest;      // เขียนทับ /latest/<node> ด้วย (เฉพาะค่าสด ไม่ใช่ค่าที่ค้างใน flash)
  uint8_t node;     // node_id เจ้าของข้อมูล ใช้เลือก /latest/<node>
  uint32_t rxMs;    // T08: millis() ตอน gateway รับแพ็กเก็ตนี้ (0 = ไม่วัด เช่นรายการจาก flash หรือ node จำลอง)
  uint32_t ageMs;   // T08: node วัดค่านี้มาแล้วกี่ ms ก่อนส่ง (age_ms)
  char body[700];   // JSON (T08 เพิ่ม boot_id / gw_up_s / srv_ts จึงขยายจาก 600)
};

// ---------------- HTTPS ----------------
WiFiClientSecure fbClient;
HTTPClient fbHttp;
uint32_t fbOk = 0, fbFail = 0;
volatile uint32_t netHealthyMs = 0;   // ครั้งล่าสุดที่ "ปกติ" (ส่ง Firebase ได้ 200 หรือออนไลน์และไม่มีของค้าง) ใช้กู้ตัวเองใน netTask

void cloudBegin() {
  secureClient(fbClient);   // E5: ตรวจ cert ด้วย root CA (root_ca.h)
#ifndef SC_ROOT_CA
  Serial.println("[CLOUD] ⚠️ USE_ROOT_CA = 0 → ไม่ตรวจ certificate");
#endif
  if (!fbAuthEnabled()) Serial.println("[CLOUD] ⚠️ ไม่ได้ตั้ง FB_EMAIL → ไม่ล็อกอิน (ใช้ได้กับ rules test mode เท่านั้น)");
  fbHttp.setReuse(true);    // keep-alive: ไม่ต้อง handshake TLS ใหม่ทุกครั้ง เร็วขึ้นมาก
  fbHttp.setConnectTimeout(8000);
  fbHttp.setTimeout(8000);
}

// ปิด TLS keep-alive ของ Firebase คืน RAM (~40 KB) ก่อนเปิด TLS ตัวอื่น (LINE / ต่ออายุ token)
// ESP32 heap ไม่พอให้ TLS 2 session อยู่พร้อมกัน → ถ้าไม่ปิด LINE จะได้ "SSL - Memory allocation failed (-32512)"
// คำขอ Firebase ครั้งถัดไปจะ handshake ใหม่เอง (ช้าขึ้นแค่ครั้งเดียว ~0.5–1 วิ)
void cloudReleaseTls() {
  fbHttp.end();
  fbClient.stop();
}

int fbRequest(const char *method, const String &path, const String &body) {
  if (WiFi.status() != WL_CONNECTED) return -1;
  String auth;
  if (fbAuthEnabled()) {
    if (!fbTokenFresh()) cloudReleaseTls();   // ต่ออายุ/ล็อกอินต้องเปิด TLS อีกตัว → ปิดของ Firebase ก่อน
    String tok = fbToken();
    if (!tok.length()) { fbFail++; return -3; }   // ล็อกอินไม่ได้ (รหัสผิด / quota / เน็ต) เก็บลง flash ไว้ก่อน
    auth = "?auth=" + tok;
  } else if (strlen(DB_AUTH)) {
    auth = String("?auth=") + DB_AUTH;
  }
  if (!fbHttp.begin(fbClient, String(DB_URL) + path + ".json" + auth)) return -2;
  fbHttp.addHeader("Content-Type", "application/json");
  int code = fbHttp.sendRequest(method, body);
  fbHttp.end();
  if (code == 401 && fbAuthEnabled()) fbTokenRejected();
  if (code != 200) {
    fbClient.stop();        // เริ่ม connection ใหม่รอบหน้า
    fbFail++;
    Serial.printf("[CLOUD] %s %s -> %d\n", method, path.c_str(), code);
    gwSetErr("rtdb %d", code);
  } else {
    fbOk++;
    netHealthyMs = millis();
#if defined(VIDEO_MODE) && VIDEO_MODE
    Serial.printf("[CLOUD] OK %s %s -> Firebase\n", method, path.c_str());
#endif
  }
  return code;
}

// อัปโหลด 1 รายการ: ถ้ามี key ใช้ PATCH ครั้งเดียวเขียนทั้ง /readings/<key> และ /latest/<node>
bool fbUpload(const UpItem &it) {
  if (it.key[0]) {
    String b = String("{\"") + it.path + "/" + it.key + "\":" + it.body;
    if (it.latest) b += String(",\"latest/") + String((int)it.node) + "\":" + it.body;
    b += "}";
    return fbRequest("PATCH", "/", b) == 200;
  }
  int code = fbRequest("POST", String("/") + it.path, it.body);
  if (code == 200 && it.latest) fbRequest("PUT", String("/latest/") + String((int)it.node), it.body);
  return code == 200;
}

// ---------------- คิวบน flash (LittleFS) ----------------
// ไฟล์ /queue.txt  บรรทัดละรายการ: path<TAB>key<TAB>json
// อยู่รอดแม้ gateway ดับ/รีเซ็ต พอเน็ตกลับมา netTask ค่อย ๆ ไล่ส่ง (เก่าสุดก่อน)
//
// 5 ธ.ค.: รอบทดสอบ 24 ชม. คิวเดิม (300 KB) เต็มใน 55 นาที (1 แถว ~450 B ไม่ใช่ ~300 B) แล้วทิ้งข้อมูลใหม่ทั้งหมด
// → หายไป 11.5 ชม.  แก้เป็น:
//   1. คิวใหญ่ขึ้น (สูงสุด 900 KB หรือ 60% ของ LittleFS)
//   2. ใกล้เต็มแล้ว "เก็บห่างขึ้น" แทนทิ้งทั้งหมด (เฉพาะ readings, drinks/refills เก็บทุกรายการ)
//        ใช้ไป < 60%  เก็บทุกแถว (ทุก 5 วิ)      ≈ 1.6 ชม.
//        60–85%       เก็บ 1 ใน 6  (ทุก 30 วิ)   ≈ 4 ชม.
//        85–100%      เก็บ 1 ใน 60 (ทุก 5 นาที)  ≈ 20 ชม.
//   3. ส่งของค้างแบบจำตำแหน่ง (/queue.pos) ไม่ต้องเขียนไฟล์ใหม่ทั้งไฟล์ทุกรอบ (เดิมต้องมีที่ว่างเท่าตัวไฟล์)
const char *QFILE = "/queue.txt";
const char *QPOS  = "/queue.pos";
const char *QTMP  = "/queue.tmp";       // ไฟล์ชั่วคราวของเวอร์ชันเก่า ลบทิ้งตอนบูต
size_t   qMax = 300 * 1024;             // ตั้งใหม่ตอน storeBegin ตามขนาด LittleFS
const uint32_t THIN_MID = 6, THIN_HIGH = 60;
bool fsOk = false;
uint32_t storeCount = 0, storeDropped = 0, storeThinned = 0;
uint32_t qPos = 0;                      // ส่งไปแล้วถึง byte ไหนของ queue.txt
uint32_t thinCounter = 0;

void qPosSave() {
  File p = LittleFS.open(QPOS, FILE_WRITE);
  if (p) { p.print(qPos); p.close(); }
}

void storeBegin() {
  fsOk = LittleFS.begin(false);
  if (!fsOk) {
    // ครั้งแรกที่ใช้ flash ส่วนนี้ จะเห็น "Corrupted dir pair ... (-84)" ด้านบน เป็นเรื่องปกติ → ฟอร์แมตครั้งเดียว
    Serial.println("[STORE] flash ยังไม่เคยใช้/เสีย → ฟอร์แมต LittleFS (ครั้งเดียว)");
    fsOk = LittleFS.begin(true);
  }
  if (!fsOk) {
    Serial.println("[STORE] LittleFS ใช้ไม่ได้ → ไม่มีคิว offline (เช็ค Partition Scheme ต้องมีส่วน SPIFFS/FS)");
    return;
  }
  LittleFS.remove(QTMP);
  qMax = min((size_t)(900 * 1024), LittleFS.totalBytes() * 6 / 10);
  qPos = 0;
  File p = LittleFS.open(QPOS, FILE_READ);
  if (p) { qPos = p.readString().toInt(); p.close(); }
  File f = LittleFS.open(QFILE, FILE_READ);
  storeCount = 0;
  if (f) {
    if (qPos > f.size()) qPos = 0;
    f.seek(qPos);
    while (f.available()) { if (f.readStringUntil('\n').length()) storeCount++; }
    f.close();
  }
  Serial.printf("[STORE] LittleFS พร้อม (%u/%u KB) คิวสูงสุด %u KB  ค้างใน flash %lu รายการ\n",
                (unsigned)(LittleFS.usedBytes() / 1024), (unsigned)(LittleFS.totalBytes() / 1024),
                (unsigned)(qMax / 1024), (unsigned long)storeCount);
}

bool storeAppend(const UpItem &it) {
  if (!fsOk) return false;
  File f = LittleFS.open(QFILE, FILE_APPEND);
  if (!f) return false;
  size_t size = f.size();
  size_t pending = size > qPos ? size - qPos : 0;          // ส่วนที่ยังไม่ได้ส่ง
  size_t freeB = LittleFS.totalBytes() - LittleFS.usedBytes();
  if (pending > qMax || freeB < 32 * 1024) {               // เต็มจริง ๆ → ทิ้งค่าใหม่
    f.close();
    storeDropped++;
    return false;
  }
  if (strcmp(it.path, "readings") == 0) {                  // ใกล้เต็ม → เก็บห่างขึ้น (ดื่ม/เติมน้ำเก็บทุกครั้ง)
    uint32_t every = pending > qMax * 85 / 100 ? THIN_HIGH : pending > qMax * 60 / 100 ? THIN_MID : 1;
    if (every > 1 && (thinCounter++ % every) != 0) { f.close(); storeThinned++; return true; }
  }
  f.print(String(it.path) + "\t" + it.key + "\t" + it.body + "\n");
  f.close();
  storeCount++;
  return true;
}

// ส่งที่ค้างใน flash ได้สูงสุด maxItems รายการ คืนจำนวนที่ส่งสำเร็จ
int storeFlush(int maxItems) {
  if (!fsOk || storeCount == 0) return 0;
  File in = LittleFS.open(QFILE, FILE_READ);
  if (!in) { storeCount = 0; qPos = 0; LittleFS.remove(QPOS); return 0; }
  if (qPos > in.size()) qPos = 0;
  in.seek(qPos);
  int sent = 0;
  uint32_t used = 0;                       // แถวที่ผ่านไปแล้ว (ส่งสำเร็จ + แถวเสียที่ทิ้ง)
  while (sent < maxItems && in.available()) {
    String line = in.readStringUntil('\n');
    uint32_t after = in.position();
    if (line.length() == 0) { qPos = after; continue; }
    int t1 = line.indexOf('\t'), t2 = line.indexOf('\t', t1 + 1);
    if (t1 <= 0 || t2 <= t1) { qPos = after; used++; continue; }   // บรรทัดเสีย ทิ้ง
    UpItem it = {};
    strlcpy(it.path, line.substring(0, t1).c_str(), sizeof(it.path));
    strlcpy(it.key,  line.substring(t1 + 1, t2).c_str(), sizeof(it.key));
    strlcpy(it.body, line.substring(t2 + 1).c_str(), sizeof(it.body));
    it.latest = false;
    if (!fbUpload(it)) break;              // ยังส่งไม่ได้ รอบหน้าค่อยต่อจากตรงนี้
    sent++; used++;
    qPos = after;
  }
  bool done = !in.available();
  in.close();
  storeCount = storeCount > used ? storeCount - used : 0;
  if (done) {                              // ส่งหมดแล้ว ลบไฟล์ เริ่มใหม่
    LittleFS.remove(QFILE);
    LittleFS.remove(QPOS);
    qPos = 0;
    storeCount = 0;
    thinCounter = 0;
  } else if (used) {
    qPosSave();
  }
  if (sent) Serial.printf("[STORE] ส่งค้างสำเร็จ %d รายการ เหลือ %lu\n", sent, (unsigned long)storeCount);
  return sent;
}

// ---------------- T08: สถิติ latency node → gateway → Firebase ----------------
// เก็บเฉพาะค่าสดที่ส่งขึ้นตรง (ไม่นับรายการที่ค้างใน flash ตอนเน็ตล่ม เพราะนั่นคือเวลาเน็ตล่ม ไม่ใช่ latency)
struct LatStat {
  uint32_t n = 0;
  uint64_t sum = 0;
  uint32_t mn = UINT32_MAX, mx = 0;
  void add(uint32_t v) { n++; sum += v; if (v < mn) mn = v; if (v > mx) mx = v; }
  void print(const char *name) const {
    if (!n) { Serial.printf("  %s: ยังไม่มีข้อมูล\n", name); return; }
    Serial.printf("  %s: n=%lu  mean=%lu  min=%lu  max=%lu ms\n", name, (unsigned long)n,
                  (unsigned long)(sum / n), (unsigned long)mn, (unsigned long)mx);
  }
};
LatStat latNodeGw, latGwFb, latHttps, latTotal;   // ใช้จาก netTask เท่านั้น (print อ่านจาก loop ได้ ค่าอาจเหลื่อมนิดหน่อย)

// เรียกหลังส่งรายการสดขึ้น Firebase สำเร็จ  httpsMs = เวลาเฉพาะคำขอ HTTPS
void latRecord(const UpItem &it, uint32_t httpsMs) {
  if (!it.rxMs) return;
  uint32_t gwFb = millis() - it.rxMs;      // รับจาก ESP-NOW → Firebase ตอบ 200 (รวมรอคิว + HTTPS)
  latNodeGw.add(it.ageMs);
  latGwFb.add(gwFb);
  latHttps.add(httpsMs);
  latTotal.add(it.ageMs + gwFb);
  Serial.printf("[LAT] node→gw %lu ms | gw→Firebase %lu ms (HTTPS %lu) | รวม %lu ms\n",
                (unsigned long)it.ageMs, (unsigned long)gwFb, (unsigned long)httpsMs,
                (unsigned long)(it.ageMs + gwFb));
}

void latPrint() {
  Serial.println("[LAT] สรุป latency ตั้งแต่บูต (T08):");
  latNodeGw.print("node→gateway (age_ms)");
  latGwFb.print("gateway→Firebase");
  latHttps.print("เฉพาะ HTTPS (gateway→Firebase)");
  latTotal.print("node→Firebase รวม");
}
