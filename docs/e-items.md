# E-items: หลักฐานในโค้ด + log ที่ต้องโชว์ (T21 / #51)

ไฟล์นี้บอกว่า E-item แต่ละข้ออยู่ตรงไหนในโค้ด (ไฟล์:บรรทัด ณ commit ที่เพิ่มไฟล์นี้) และตอน demo ต้องให้ดู **บรรทัดไหนใน Serial Monitor** (115200 baud) เป็นหลักฐาน

| ข้อ | ทำอะไร | บอร์ด | ไฟล์หลัก | log ที่พิสูจน์ |
|---|---|---|---|---|
| E1 | FreeRTOS 7 task + 6 queue + mutex | gateway | `gateway/gateway.ino` | `[STATUS]`, `[SIGN]`, `[ESTOP]` |
| E2 | Interrupt: PIR + ปุ่ม e-stop | gateway | `gateway/gateway.ino` | `[E2] PIR interrupt`, `[ESTOP]` |
| E4 | ACK/ส่งซ้ำ + คิวใน node + คิว flash ใน gateway | node + gateway | `node/node.ino`, `gateway/cloud.h` | `acked= resent= queued=`, `[E4]`, `[STORE]` |
| E5 | TLS ตรวจ cert + Firebase Auth + rules + ไม่มีรหัสใน git | gateway + dashboard | `gateway/root_ca.h`, `gateway/firebase_auth.h` | `[AUTH] signed in`, `Permission denied` |
| E6 | OTA มีรหัสผ่าน | node + gateway | `gateway/ota.h`, `node/node.ino` | `[OTA] พร้อม`, `[OTA] 10%…100%` |
| E7 | AI (logistic regression) รันบน ESP32 | gateway | `gateway/ai_model.h` | `[AI] p=… sign=…` |

---

## E1 · FreeRTOS: task + queue + mutex (gateway)

**สร้าง task 7 ตัว พร้อม priority** (`gateway/gateway.ino:1455-1461`)
```cpp
xTaskCreate(servoTask,  "servo",  2048,  nullptr, 4, nullptr);
xTaskCreate(nodeTask,   "node",   6144,  nullptr, 3, nullptr);
xTaskCreate(sensorTask, "sensor", 3072,  nullptr, 2, nullptr);
xTaskCreate(aiTask,     "ai",     6144,  nullptr, 2, nullptr);
xTaskCreate(netTask,    "net",    12288, nullptr, 1, nullptr);   // HTTPS/TLS ใช้ stack เยอะ
xTaskCreate(otaTask,    "ota",    8192,  nullptr, 1, nullptr);   // E6
xTaskCreate(simTask,    "sim",    4096,  nullptr, 2, nullptr);   // node จำลอง
```

**queue + mutex** (`gateway/gateway.ino:1418-1432`)
```cpp
rxQueue     = xQueueCreate(10, sizeof(RxItem));   // ESP-NOW callback → nodeTask
uploadQueue = xQueueCreate(6, sizeof(UpItem));    // nodeTask → netTask
servoQueue  = xQueueCreate(1, sizeof(int));       // ใครก็ได้ → servoTask (xQueueOverwrite)
lineQueue   = xQueueCreate(2, sizeof(LineMsg));   // aiTask → netTask
logQueue, diagQueue                               // log / สุขภาพ node → netTask
stateMutex  = xSemaphoreCreateMutex();            // ล็อก struct S ที่หลาย task ใช้ร่วม
```
ตัวล็อกแบบ RAII อยู่ที่ `gateway/gateway.ino:183-184` (`struct Lock { Lock() { xSemaphoreTake(stateMutex, portMAX_DELAY); } ... }`)

**เหตุผลเรื่อง priority (ต้องอธิบายตอน Q&A)**

| task | priority | stack | ทำไม |
|---|---|---|---|
| servoTask | 4 (สูงสุด) | 2 KB | คุม actuator + เช็ค e-stop ทุก 20–50 ms ต้องหยุดเซอร์โวทันทีแม้ task อื่นยุ่ง (ความปลอดภัยมาก่อน) |
| nodeTask | 3 | 6 KB | ต้องตอบ ACK ให้ node ภายใน 250 ms (`ACK_TIMEOUT_MS` ใน node) ถ้าช้า node จะคิดว่าหายแล้วส่งซ้ำ |
| sensorTask / aiTask / simTask | 2 | 3–6 KB | ทำงานเป็นรอบ (ทุก 5 วิ / 10 วิ) ช้าไปไม่กี่ ms ไม่เป็นไร |
| netTask / otaTask | 1 (ต่ำสุด) | 12 / 8 KB | HTTPS/TLS ใช้เวลาหลายร้อย ms ถึงหลายวินาที ถ้า priority สูงจะบล็อก task อื่น ให้ทำตอนว่าง; TLS ทุกตัวอยู่ใน netTask ตัวเดียวกัน ไม่ให้ 2 การเชื่อมต่อแย่ง RAM กัน |

**การไหลของข้อมูล:** ESP-NOW callback → `rxQueue` → nodeTask (ACK, กันซ้ำ, ตรวจการดื่ม) → `uploadQueue` → netTask (Firebase) ; aiTask → `servoQueue` → servoTask และ → `lineQueue` → netTask (LINE)

**log ที่โชว์:** พิมพ์ `s` ใน Serial ได้ `[STATUS] rx=… dup=… upDrop=… fbOk=…` (ตัวนับจากหลาย task), ตอน AI ยกป้ายเห็น `[SIGN] UP (…)` แล้วเซอร์โวขยับทันที

---

## E2 · Interrupt (gateway)

**ISR สั้นที่สุด แค่นับ/ตั้ง flag ไม่มี Serial หรือ delay** (`gateway/gateway.ino:148-152`)
```cpp
volatile uint32_t motionCount = 0, lastMotionMs = 0;
volatile bool estop = false;
void IRAM_ATTR onMotion() { motionCount = motionCount + 1; lastMotionMs = millis(); }
void IRAM_ATTR onStop()   { estop = true; }
```

**ผูก ISR กับขา** (`gateway/gateway.ino:1412-1413`)
```cpp
attachInterrupt(digitalPinToInterrupt(PIR_PIN), onMotion, RISING);   // PIR GPIO27
attachInterrupt(digitalPinToInterrupt(STOP_BTN), onStop, FALLING);   // ปุ่ม e-stop
```

**task มาอ่านทีหลัง (deferred processing)**
- sensorTask พิมพ์หลักฐานว่า ISR ทำงาน (`gateway/gateway.ino:824-830`) → `[E2] PIR interrupt +1 (รวม 5 ครั้ง) ISR นับไว้ → sensorTask อ่านทีหลัง`
- aiTask ใช้ `lastMotionMs` เป็น feature `present` (`gateway/gateway.ino` ใน `computeFeaturesLocked`)
- servoTask เห็น `estop` แล้วตัด PWM ทันที (`gateway/gateway.ino:248-249` / `277-278`) → `[ESTOP] หยุดเซอร์โวแล้ว (พิมพ์ c เพื่อปลด)`

**วิธีโชว์:** โบกมือหน้า PIR → เห็น `[E2] PIR interrupt` ภายใน 5 วิ ; กดปุ่ม e-stop ตอนป้ายกำลังยก → เซอร์โวหยุด + `[ESTOP]` ; พิมพ์ `c` เพื่อปลด

---

## E4 · สื่อสารแบบไม่ทำข้อมูลหาย (node + gateway)

**1) node: คิวใน RAM + รอ ACK** (`node/node.ino:118-125`, `477-565`)
```cpp
const uint32_t ACK_TIMEOUT_MS = 250;
const int      QUEUE_MAX      = 60;     // 60 ค่า × 5 วิ = เก็บได้ 5 นาที
...
bool sendHeadAndWaitAck() {             // ส่งหัวคิว แล้วรอ ACK ที่ seq ตรงกัน
  ...
  while (millis() - t0 < ACK_TIMEOUT_MS) {
    if (ackReceived && lastAckSeq == p.msg.seq) { ... return true; }
  }
  return false;                         // ไม่ได้ ACK → อยู่ในคิว ส่งใหม่รอบหน้า
}
```
log ของ node ทุก 5 วิ (`node/node.ino:659`): `seq=120  w=350.0 g  d=42.0 cm  | acked=118 resent=3 queued=0 dropped=0 macFail=0`

**2) gateway: ตอบ ACK + กันค่าซ้ำ** (`gateway/gateway.ino:308-335`, `690-702`)
```cpp
sendAck(it);                            // ตอบรับก่อน แม้จะเป็นค่าซ้ำ
if (isDuplicate(m, &firstDup)) { ... S.dupCount++; continue; }   // จำ (node, boot_id, seq) 32 ค่าล่าสุด
```
log: `[E4] ค่าซ้ำ node1 seq=57 (ACK รอบก่อนหาย node เลยส่งซ้ำ) → ตอบ ACK แต่ไม่บันทึกซ้ำ`

**3) gateway: เน็ตล่ม → เก็บลง flash (LittleFS) แล้วส่งต่อทีหลัง** (`gateway/gateway.ino:1253-1262`, `gateway/cloud.h:192-275`)
```cpp
if (!ok) storeAppend(it);                          // ส่งไม่ได้ → ต่อท้ายไฟล์คิวใน flash
...
else if (online && storeCount > 0) storeFlush(10); // ว่าง + ออนไลน์ → ไล่ส่งของค้าง ตามลำดับเวลา
```
log:
- `[E4] ส่งขึ้น cloud ไม่ได้ → เก็บลง flash (LittleFS) ค้าง 1 รายการ เน็ตกลับมาจะส่งต่อเอง`
- `[STORE] ส่งค้างสำเร็จ 10 รายการ เหลือ 32`
- `[STATUS] … flash=32(drop 0 thin 0)`

**วิธีโชว์ (ทำ 2 อย่าง):**
1. ปิด gateway 30 วิ → node ขึ้น `queued=6` เพิ่มเรื่อย ๆ → เปิด gateway → `queued` ลดเหลือ 0, `resent` เพิ่ม
2. ปิด hotspot 1 นาที → gateway ขึ้น `[E4] … เก็บลง flash` → เปิด hotspot → `[STORE] ส่งค้างสำเร็จ` และกราฟบน dashboard ไม่มีช่องว่าง

---

## E5 · ความปลอดภัย (gateway + cloud + dashboard)

**1) TLS ตรวจ certificate จริง (ไม่ใช้ setInsecure)** (`gateway/root_ca.h:13`, `369`; `gateway/firebase_auth.h:89-96`)
```cpp
#define SC_ROOT_CA ROOT_CA_BUNDLE   // GTS Root R1 (Google/Firebase) + DigiCert (LINE) ...
c.setCACert(SC_ROOT_CA);            // ใช้กับ Firebase, Auth และ LINE
```
ทดสอบทุกโฮสต์ด้วย `tests/t12_tls` ; ถ้าบูตแล้วเห็น `[CLOUD] ⚠️ USE_ROOT_CA = 0` แปลว่าปิดอยู่ (ห้ามใช้ตอน demo)

**2) gateway ล็อกอิน Firebase Auth ก่อนเขียน** (`gateway/firebase_auth.h:113`, `165`; `gateway/cloud.h:66-68`)
```cpp
String tok = fbToken();            // signInWithPassword → idToken อายุ 1 ชม. ต่ออายุด้วย refreshToken
auth = "?auth=" + tok;             // ทุกคำขอ RTDB แนบ token
```
มี backoff กันยิงล็อกอินรัว (#48, PR #59 + #65) log: `[AUTH] signed in  uid=…`, `[AUTH] token refreshed`

**3) rules ให้ gateway uid เดียวเขียนได้** (`firebase/database.rules.json`)
```json
".read":  "auth != null",
".write": "auth != null && auth.uid === '<GATEWAY_UID>'"
```
**4) dashboard ต้องล็อกอิน** (`dashboard/app.js:1169-1202` ใช้ `signInWithEmailAndPassword`)

**5) ไม่มีรหัสใน git** (`.gitignore`: `secrets.h`, `**/secrets.h`, `dashboard/config.js`) มีแต่ `secrets.example.h`

**วิธีโชว์:** เปิด `https://<DB_URL>/latest.json` ในเบราว์เซอร์แบบไม่ล็อกอิน → ได้ `"Permission denied"` (แคปภาพ) ; เปิด dashboard ใหม่ → เด้งหน้า login ; Serial บูตขึ้น `[AUTH] signed in`

---

## E6 · OTA อัปเดต firmware ผ่าน Wi-Fi (gateway + node)

**gateway** (`gateway/ota.h:30-64`, task ที่ `gateway/gateway.ino:1460`)
```cpp
ArduinoOTA.setHostname(OTA_HOSTNAME);   // smartcoaster-gw
ArduinoOTA.setPassword(OTA_PASSWORD);   // รหัสอยู่ใน secrets.h (ไม่อยู่ใน git)
ArduinoOTA.onStart([]() { otaActive = true; ... });   // พัก netTask + ตัด PWM เซอร์โว ระหว่างอัป
```
**node** (`node/node.ino:371-406`) host `smartcoaster-node1` รหัสเดียวกันใน `node/secrets.h`

log: `[OTA] พร้อม: เลือก Port "smartcoaster-gw at 192.168.x.x"` → `[OTA] เริ่มรับ firmware ใหม่` → `[OTA] 10%` … `[OTA] เสร็จ 100% → รีบูตเข้าโค้ดใหม่`

**วิธีโชว์ (อัดคลิป):** Arduino IDE → Tools → Port → network port → Upload → ใส่รหัส → ดู % ใน Serial (ผ่าน USB อีกเครื่อง) หรือดูบอร์ดรีบูตแล้ว version ใหม่ขึ้น ; ถ้าล้ม ดูตารางแก้ปัญหาใน `docs/ota-e6.md`

---

## E7 · AI รันบน ESP32 (gateway)

**โมเดลถูกแปลงเป็น C header อัตโนมัติจาก `ai/train.py`** (`gateway/ai_model.h`)
```cpp
#define AI_N_FEATURES 7   // mins_since_drink, ml_last_hour, ml_today, room_t, room_rh, present, sound_p2p
static inline float aiPredict(const float *x) {
  float z = AI_B;
  for (int i = 0; i < AI_N_FEATURES; i++) z += AI_W[i] * (x[i] - AI_MEAN[i]) / AI_STD[i];
  return 1.0f / (1.0f + expf(-z));          // ความเสี่ยงว่าชั่วโมงหน้าจะดื่มไม่พอ
}
```
**inference บนบอร์ด ทุก 10 วิ ใน aiTask** (`gateway/gateway.ino:909-915`, `969`) ไม่ส่งไป cloud ให้คิด → ทำงานได้แม้เน็ตล่ม (closed loop: AI → ป้ายเซอร์โว + LINE)

log: `[AI] p=0.74 sign=UP | mins_since_drink=95.0 ml_last_hour=0.0 ml_today=250.0 room_t=28.1 …` (พิมพ์ `w` = อธิบายว่าทำไมยก/ไม่ยก)

---

## เช็กลิสต์หลักฐานที่ทีมต้องเก็บ (ใส่สไลด์ 1 หน้า + report 1 หัวข้อ)
- [ ] E1: แคป `[STATUS]` + ตาราง priority ด้านบน
- [ ] E2: แคป `[E2] PIR interrupt` และ `[ESTOP] หยุดเซอร์โวแล้ว`
- [ ] E4: แคป node `queued=` เพิ่มแล้วลดเป็น 0 และ gateway `[E4] … เก็บลง flash` → `[STORE] ส่งค้างสำเร็จ`
- [ ] E5: ภาพ `Permission denied` + หน้า login dashboard + `[AUTH] signed in`
- [ ] E6: คลิป OTA (เห็น % จนถึง 100%)
- [ ] E7: แคป `[AI] p=… sign=UP` คู่กับป้ายยกจริง
