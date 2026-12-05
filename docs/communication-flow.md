# Logical Communication Flow — SmartCoaster

เอกสารนี้อธิบายว่าข้อมูลไหลจาก coaster (node) ไปถึง cloud, dashboard, LINE และกลับมาสั่ง actuator อย่างไร
อ้างอิงจากโค้ดบน `main`: `node/node.ino`, `common/msg.h`, `gateway/gateway.ino`, `gateway/cloud.h`,
`gateway/firebase_auth.h`, `gateway/line_push.h`, `gateway/line_notify.h`, `gateway/ota.h`, `gateway/sim_nodes.h`,
`dashboard/app.js`, `firebase/database.rules.json`

---

## 1. ภาพรวม (Logical view)

```mermaid
flowchart LR
  subgraph NODE["Node (coaster, ESP32, แบต 18650)"]
    HX[HX711 + load cell] --> NL[loop ทุก 5 s]
    US[HC-SR04] --> NL
    NL --> NQ[(RAM queue 60 ค่า)]
  end

  subgraph GW["Gateway (ESP32, USB 5V, FreeRTOS)"]
    RX[ESP-NOW onRecv] -->|rxQueue 10| NT[nodeTask<br/>ACK + dedup + drink detect]
    SIM[simTask<br/>node 2,3 จำลอง] -->|rxQueue| NT
    ST[sensorTask 5 s<br/>DHT11, KY-038] --> S[(shared state<br/>mutex)]
    ISR[ISR: PIR, e-stop] --> S
    NT --> S
    S --> AI[aiTask 10 s<br/>logistic regression]
    AI -->|servoQueue 1| SV[servoTask → SG90 ธง]
    AI -->|lineQueue 2| NET
    NT -->|uploadQueue 6| NET[netTask<br/>HTTPS]
    NET <--> FS[(LittleFS<br/>/queue.txt)]
    OTA[otaTask<br/>ArduinoOTA]
  end

  NQ -- "ESP-NOW NodeMsg 25 B" --> RX
  NT -- "ESP-NOW AckMsg 9 B" --> NQ

  NET -- "HTTPS + Firebase Auth idToken" --> RTDB[(Firebase RTDB<br/>/latest /readings /drinks /refills)]
  NET -- "HTTPS Bearer token" --> LINE[LINE Messaging API] --> USER((ผู้ใช้ / มือถือ))
  RTDB -- "WebSocket (Firebase JS SDK)" --> DASH[Dashboard<br/>Firebase Hosting + login]
  DASH --> USER
  PC[คอม Arduino IDE] -. "OTA ผ่าน WiFi (mDNS + รหัสผ่าน)" .-> OTA
  PC -. OTA .-> NODE
```

| ช่วง (link) | Protocol / ตัวกลาง | ทิศทาง | ความปลอดภัย |
|---|---|---|---|
| Node ↔ Gateway | ESP-NOW (unicast, 2.4 GHz, ช่องเดียวกับ WiFi ของ gateway) | 2 ทาง: DATA ไป, ACK กลับ | ไม่เข้ารหัส (`peer.encrypt = false`) กรองด้วย version/type/node_id/boot_id |
| Gateway → Firebase RTDB | HTTPS REST (`PATCH /.json`, `PUT /latest/<id>.json`, `POST /<path>.json`) | ทางเดียว (เขียน) | TLS ตรวจ cert ด้วย root CA (`root_ca.h`) + `?auth=<idToken>` |
| Gateway → Firebase Auth | HTTPS `signInWithPassword` / `securetoken` refresh | request/response | TLS + email/password ของ gateway |
| Gateway → LINE | HTTPS `POST /v2/bot/message/push` (หรือ `broadcast`) | ทางเดียว | TLS + `Authorization: Bearer <channel token>` |
| Firebase → Dashboard | Firebase JS SDK (`onValue`, realtime) | server push ไป browser | ต้องล็อกอิน Firebase Auth (rules: `.read: auth != null`) |
| คอม → Gateway / Node | ArduinoOTA (UDP invite + TCP stream, mDNS `smartcoaster-gw` / `smartcoaster-node1`) | ทางเดียว | รหัสผ่าน `OTA_PASSWORD` |

---

## 2. Sequence: รอบปกติ (ทุก 5 วินาที)

```mermaid
sequenceDiagram
  autonumber
  participant N as Node (coaster)
  participant G as Gateway nodeTask
  participant A as Gateway aiTask
  participant S as servoTask / SG90
  participant Net as Gateway netTask
  participant FB as Firebase RTDB
  participant L as LINE API
  participant D as Dashboard

  loop ทุก 5 s
    N->>N: อ่าน weight_g (HX711), dist_cm (HC-SR04)<br/>seq++ แล้วใส่คิว
    N->>G: ESP-NOW NodeMsg {node_id, boot_id, seq, age_ms, queued, weight_g, dist_cm, batt_mv}
    G-->>N: ESP-NOW AckMsg {node_id, boot_id, seq} (ตอบก่อนประมวลผล)
    Note over N: ได้ ACK ภายใน 250 ms → ลบออกจากคิว, LED กะพริบ 1 ครั้ง
    G->>G: dedup (node_id, boot_id, seq)<br/>guard rail ค่าเซนเซอร์<br/>DrinkDetector → EV_DRINK / EV_REFILL / ...
    G->>Net: uploadQueue: UpItem readings (+ drinks/refills ถ้ามีเหตุการณ์)
    Net->>FB: PATCH / {"readings/ts-node-seq": {...}, "latest/node": {...}}
    FB-->>Net: 200 OK
    FB-->>D: onValue("/latest") realtime update
  end

  loop ทุก 10 s
    A->>A: features 7 ตัว → p = aiPredict(x)
    alt p ≥ 0.70 หรือไม่ดื่ม ≥ 90 นาที และไม่มีเงื่อนไขห้ามยก
      A->>S: servoQueue ← SIGN_UP (ยกธง)
      A->>Net: lineQueue ← ข้อความ "ยกธง" (เหตุผลของ AI)
      Net->>L: POST /v2/bot/message/push
      L-->>Net: 200
    else p ≤ 0.62 (และค้าง ≥ 1 นาที) หรือดื่มแล้ว
      A->>S: servoQueue ← SIGN_DOWN (ลดธง)
    end
    Note over A,Net: ธงยกค้าง ≥ 10 นาทียังไม่ดื่ม → LINE เตือน GENTLE/URGENT<br/>ซ้ำทุก 30 นาที, ห่างกัน ≥ 20 นาที, ≤ 6 ข้อความ/วัน
  end

  Note over N,G: เมื่อดื่ม: nodeTask เจอ EV_DRINK → ลดธงทันที (setSignLocked(false)) ไม่ต้องรอรอบ AI
```

### ขั้นตอนเป็นข้อ ๆ

1. **Node วัดค่า** ทุก `SEND_EVERY_MS = 5000` ms สร้าง `NodeMsg` ใส่ `seq` เพิ่มทีละ 1 แล้วเข้าคิวใน RAM ก่อนเสมอ
2. **Node ส่งจากหัวคิว** (เก่าสุดก่อน) ด้วย `esp_now_send` แล้วรอ `AckMsg` ที่ `seq` ตรงกันภายใน `ACK_TIMEOUT_MS = 250` ms
   รอบหนึ่งไล่ส่งได้สูงสุด `SEND_PER_ROUND = 6` ค่า (ไล่คิวที่ค้างได้เร็วกว่าอัตราเกิดข้อมูล 6 เท่า)
3. **Gateway รับใน ESP-NOW callback** ตรวจ `len == sizeof(NodeMsg)`, `version == 2`, `type == MSG_DATA`
   แล้วโยนเข้า `rxQueue` (ไม่รอ ถ้าเต็มก็ทิ้ง เพราะ node จะส่งซ้ำเองเมื่อไม่ได้ ACK)
4. **nodeTask ตอบ ACK ก่อน** แม้เป็นข้อมูลซ้ำ (ACK อาจหายรอบก่อน) จากนั้นตัดค่าซ้ำด้วยตาราง `(node_id, boot_id, seq)` 32 ค่าล่าสุด
5. **ประมวลผล**: guard rail (น้ำหนัก −100…3000 g, ระยะ 2…400 cm) → `DrinkDetector` → อัปเดต state (ยอดดื่มวันนี้, ดื่มล่าสุด)
   แล้วสร้าง JSON ใส่ `uploadQueue`
6. **netTask** ส่งขึ้น Firebase ด้วย `PATCH /` ครั้งเดียวเขียนทั้ง `/readings/<key>` และ `/latest/<node_id>`
7. **aiTask** ทุก 10 s คำนวณความเสี่ยง ตัดสินยก/ลดธงผ่าน `servoQueue` และสร้างข้อความ LINE ผ่าน `lineQueue`
8. **Dashboard** ฟัง `/latest` แบบ realtime แสดงค่าล่าสุดของ node ที่เลือก และ query `/drinks`, `/refills`, `/readings` ย้อนหลัง

---

## 3. รูปแบบข้อความ (Message formats)

### 3.1 ESP-NOW (`common/msg.h`, `MSG_VERSION = 2`, struct แบบ `packed`, little-endian)

**`NodeMsg` — node → gateway (25 bytes)**

| offset | field | type | ความหมาย |
|---|---|---|---|
| 0 | `version` | uint8 | = 2 (ไม่ตรง = gateway ทิ้ง) |
| 1 | `type` | uint8 | `MSG_DATA = 1` |
| 2 | `node_id` | uint8 | 1 = coaster จริง, 2/3 = จำลอง |
| 3 | `boot_id` | uint16 | สุ่มใหม่ทุกครั้งที่ node บูต ใช้คู่กับ `seq` กันข้อมูลซ้ำ |
| 5 | `seq` | uint32 | เลขลำดับ เริ่ม 1 ทุกบูต ใช้วัด packet delivery rate |
| 9 | `age_ms` | uint32 | ค่านี้วัดมาแล้วกี่ ms (> 0 = ค่าค้างคิวที่ส่งซ้ำ) |
| 13 | `queued` | uint8 | node ยังมีค่าค้างคิวอีกกี่ค่า |
| 14 | `weight_g` | float32 | น้ำหนักบนแท่น (g), `NaN` = HX711 ไม่ตอบ |
| 18 | `dist_cm` | float32 | ระยะ ultrasonic, `-1` = ไม่มี echo |
| 22 | `batt_mv` | uint16 | แรงดันแบต (ตอนนี้ node ส่ง 0 = ยังไม่วัด) |

**`AckMsg` — gateway → node (9 bytes)**

| offset | field | type | ความหมาย |
|---|---|---|---|
| 0 | `version` | uint8 | = 2 |
| 1 | `type` | uint8 | `MSG_ACK = 2` |
| 2 | `node_id` | uint8 | ต้องตรงกับ `NODE_ID` ของ node |
| 3 | `boot_id` | uint16 | ต้องตรงกับ `bootId` ปัจจุบันของ node (ACK ของรอบบูตก่อนจะถูกทิ้ง) |
| 5 | `seq` | uint32 | seq ที่ gateway ได้รับแล้ว |

### 3.2 Firebase RTDB (JSON)

โครงสร้างฐานข้อมูล:

```
/
├── latest/
│   ├── 1   { ...reading ล่าสุดของ node 1... }   ← ถูกเขียนทับทุก 5 s
│   ├── 2   { ..., "sim": true }
│   └── 3
├── readings/<ts>-<node>-<seq>   ← history ทุกค่า (indexOn ts)
├── drinks/<ts>-<node>-<seq>     ← เหตุการณ์ดื่ม (indexOn ts)
└── refills/<ts>-<node>-<seq>    ← เหตุการณ์เติมน้ำ (indexOn ts)
```

key = `epochMs - age_ms` ต่อด้วย `node_id-seq` จึงเรียงตามเวลาวัดจริง และส่งซ้ำแล้วไม่เกิดแถวซ้ำ (เขียนทับ key เดิม)
ถ้ายังไม่ได้เวลา NTP จะใช้ `POST` ให้ Firebase สร้าง key และใส่ `ts: {".sv": "timestamp"}` แทน

**reading (`/readings/*` และ `/latest/<node>`)**

```json
{
  "node_id": 1, "boot_id": 41235, "seq": 812,
  "weight_g": 312.4, "dist_cm": 46.2, "batt_mv": 0,
  "rssi": -48, "age_ms": 0, "pkts_retried": 3,
  "room_t": 27.0, "room_rh": 58.0, "sound_p2p": 180, "motion_count": 42,
  "cup": true, "ml_today": 640, "mins_since_drink": 23.5,
  "ai_p": 0.41, "ai_x": [23.5, 120, 640, 27, 58, 1, 180],
  "sign_up": false, "present": true, "estop": false, "line_sent": false,
  "gw_up_s": 3600,
  "ts": 1764830000000, "srv_ts": {".sv": "timestamp"}
}
```

- `ai_p`, `ai_x` มีเฉพาะ node 1 (node อื่นไม่ผ่าน AI) `ai_x` เก็บไว้ให้ `ai/train.py` เทรนใหม่
- `srv_ts` ให้ server ใส่เวลาที่บันทึกจริง ใช้คู่กับ `ts` คำนวณ latency ใน `tools/metrics.py`
- `sim: true` = node จำลอง, `demo: true` = อัดตอน `VIDEO_MODE` (ทั้งสองแบบ `train.py` ไม่เอาไปเทรน)

**drink / refill (`/drinks/*`, `/refills/*`)**

```json
{ "node_id": 1, "type": "drink", "ml": 35, "w_from": 312.4, "w_to": 277.4,
  "ml_today": 675, "ts": 1764830005000 }
```

**ตัวอย่าง request จริงที่ gateway ส่ง**

```
PATCH https://<project>.firebasedatabase.app/.json?auth=<idToken>
Content-Type: application/json

{"readings/1764830000000-1-812": {...}, "latest/1": {...}}
```

### 3.3 LINE Messaging API

```
POST https://api.line.me/v2/bot/message/push
Authorization: Bearer <LINE_TOKEN>
{"to": "<LINE_USER_ID>", "messages": [{"type": "text", "text": "..."}]}
```

ถ้าไม่ได้ตั้ง `LINE_USER_ID` จะใช้ `POST /v2/bot/message/broadcast` (ไม่มี `to`) ส่งถึงเพื่อนทุกคนของ OA

---

## 4. Rates และ timings

| รายการ | ค่า | ที่มา |
|---|---|---|
| node ส่งข้อมูล | ทุก 5 s | `SEND_EVERY_MS` |
| รอ ACK | 250 ms ต่อแพ็กเก็ต | `ACK_TIMEOUT_MS` |
| ส่งค้างได้ต่อรอบ | 6 ค่า | `SEND_PER_ROUND` |
| คิว node | 60 ค่า (≈ 5 นาที) เต็มแล้วทิ้งเก่าสุด | `QUEUE_MAX` |
| กำลังส่ง node | 8.5 dBm (ลด inrush, ห่าง gateway ไม่กี่เมตร) | `TX_POWER_QDBM = 34` |
| gateway อ่าน DHT11 / KY-038 | ทุก 5 s | `SENSE_EVERY_MS` |
| AI inference | ทุก 10 s, อุ่นเครื่อง 60 s หลังบูต | `AI_EVERY_MS`, `AI_WARMUP_MS` |
| ยก / ลดธง | p ≥ 0.70 / p ≤ 0.62, ค้างอย่างน้อย 60 s | `AI_P_UP`, `AI_P_DOWN`, `MIN_DWELL_MS` |
| กฎตายตัว | ไม่ดื่ม ≥ 90 นาที → ยกธงเลย | `MAX_NO_DRINK_MIN` |
| พักธงหลังดื่ม | 15 นาที | `HOLD_DOWN_MIN` |
| node ถือว่าเงียบ | ไม่มีข้อมูลสด 60 s → ห้ามยกธงใหม่ | `NODE_STALE_MS` |
| LINE | ครั้งแรกหลังธงยกค้าง 10 นาที, ซ้ำทุก 30, ห่าง ≥ 20, ≤ 6/วัน, ลองใหม่ 1 นาที ≤ 3 ครั้ง | `line_notify.h` |
| ช่วงเงียบ | 22:00–07:00 ไม่ยกธง ไม่ส่ง LINE | `QUIET_START_H/END_H` |
| HTTPS timeout | connect 8 s / read 8 s, keep-alive | `cloud.h` |
| Firebase idToken | อายุ 1 ชม., refresh ก่อนหมด 5 นาที, พลาดแล้วรอ 15 s → 30 → 60 … ≤ 10 นาที (QUOTA_EXCEEDED รอ ≥ 10 นาที) | `firebase_auth.h` |
| WiFi reconnect (gateway) | ทุก 10 s | `netTask` |
| flash queue | ≤ 900 KB (60% ของ LittleFS); < 60% เก็บทุกแถว, 60–85% เก็บ 1/6, > 85% เก็บ 1/60 → รองรับเน็ตล่ม ~1 วัน; ไล่ส่ง 10 รายการ/รอบว่าง จำตำแหน่งใน `/queue.pos` | `qMax`, `storeFlush(10)` |
| กู้ตัวเอง (gateway) | ส่ง Firebase ไม่ได้ 10 นาที → ต่อ Wi-Fi ใหม่, 30 นาที → รีสตาร์ต (สาเหตุลง NVS → `gw_rst`) | `selfHeal()` |
| dashboard Offline | `/latest/<node>.ts` เก่ากว่า 30 s, เช็กทุก 2 s | `OFFLINE_TIMEOUT_MS` |
| node จำลอง | ทุก 5 s, node 2 รอบ 4 นาที ~30 ml, node 3 รอบ 8 นาที ~40 ml | `sim_nodes.h` |

Bandwidth: ESP-NOW ≈ 25 B / 5 s ต่อ node, HTTPS ≈ 1–1.5 KB / 5 s ต่อ node (PATCH reading + latest)

---

## 5. ช่อง WiFi และการจับคู่ node ↔ gateway

- ESP-NOW ส่งได้เฉพาะเมื่อ node กับ gateway อยู่ **ช่องเดียวกัน** และ gateway ต่อ WiFi router อยู่ จึงใช้ช่องของ router
- **Node (`NODE_OTA = 1`, มี `secrets.h`)**: ต่อ WiFi เดียวกับ gateway ภายใน 10 s แล้วใช้ `WiFi.channel()` จริง
  peer ตั้ง `channel = 0` = ตามช่องของ WiFi ที่ต่ออยู่ เปลี่ยน hotspot แล้วไม่ต้องแก้โค้ด
- **Node ต่อ WiFi ไม่ได้ / `NODE_OTA = 0`**: ล็อกช่องที่ `WIFI_CHANNEL` (ค่าที่ gateway พิมพ์ตอนบูต) และปิด auto-reconnect
  ไม่ให้วิทยุกระโดดช่องสแกนหา router
- node ส่งแบบ unicast ไปที่ `GATEWAY_MAC` ส่วน gateway เพิ่ม node เป็น peer อัตโนมัติจาก MAC ต้นทางตอนตอบ ACK ครั้งแรก
- gateway ปิด WiFi power save (`WiFi.setSleep(false)`) เพื่อไม่ให้พลาดแพ็กเก็ต ESP-NOW

---

## 6. Failure handling

```mermaid
sequenceDiagram
  autonumber
  participant N as Node
  participant G as Gateway
  participant FS as LittleFS
  participant FB as Firebase

  Note over N,G: กรณี A: ACK หาย / gateway ดับ
  N->>G: NodeMsg seq=100
  G--xN: (ACK หาย)
  Note over N: 250 ms ไม่มี ACK → seq 100 ค้างในคิว, LED ติดค้าง 1 s
  N->>G: รอบถัดไป: seq=100 (age_ms=5000), seq=101
  G-->>N: ACK 100, ACK 101
  Note over G: ถ้า seq 100 เคยมาถึงแล้ว → dedup ทิ้ง แต่ยังตอบ ACK

  Note over G,FB: กรณี B: อินเทอร์เน็ตล่ม
  G->>FB: PATCH / (ล้มเหลว / WiFi down)
  G->>FS: storeAppend → /queue.txt
  Note over G: storeCount > 0 → รายการใหม่ต่อท้ายไฟล์ (รักษาลำดับเวลา)<br/>แต่ยัง PUT /latest/node ถ้าเน็ตใช้ได้
  Note over G: เน็ตกลับมา + uploadQueue ว่าง
  G->>FB: storeFlush(10): PATCH ทีละรายการ เก่าสุดก่อน
  FB-->>G: 200 → ลบออกจากไฟล์
```

| สถานการณ์ | ระบบทำอะไร | ผลที่เห็น |
|---|---|---|
| ACK หาย / gateway ไม่ตอบ | node เก็บค่าในคิว RAM ส่งซ้ำรอบหน้า (`age_ms` บอกอายุ) | ข้อมูลไม่หายภายใน 5 นาที, ไม่ซ้ำเพราะ dedup |
| gateway ดับ > 5 นาที | คิว node เต็ม ทิ้งค่าเก่าสุด (`droppedCount`) | ช่วงเก่าสุดหาย, ค่าใหม่ยังส่ง |
| `rxQueue` เต็ม | callback ทิ้งแพ็กเก็ต ไม่ตอบ ACK | node ส่งซ้ำเอง |
| ข้อมูลซ้ำ | ตอบ ACK แต่ไม่ประมวลผล, นับ `dupCount`, `pkts_retried` | ไม่มีแถวซ้ำใน Firebase |
| ค่าเซนเซอร์ผิดช่วง | guard rail ตัดเป็น NaN / ค่าเดิม (DHT ต้องเห็นซ้ำ 3 ครั้งถ้ากระโดด) | ไม่ทำให้นับดื่มผิดหรือดัน AI |
| HX711 ไม่ตอบ | node ส่ง `weight_g = NaN` แทนการค้าง | gateway ไม่นับดื่ม |
| node เงียบ ≥ 60 s | AI ห้ามยกธงใหม่ ("node เงียบ") | dashboard ขึ้น Offline หลัง 30 s |
| WiFi gateway หลุด | `WiFi.reconnect()` ทุก 10 s, ข้อมูลลง LittleFS | ESP-NOW ยังรับได้ระหว่างนั้น |
| Firebase ตอบ ≠ 200 | `fbClient.stop()` แล้วเก็บลง flash | ส่งซ้ำทีหลัง |
| Firebase ตอบ 401 | ล้าง token → sign-in ใหม่รอบหน้า (ตามเวลารอ backoff ไม่ข้าม) | `gw_err` ใน readings |
| ล็อกอินไม่ได้ | `fbRequest` คืน −3, เก็บลง flash | — |
| flash ใกล้เต็ม / เต็ม | เก็บ readings ห่างขึ้น (`storeThinned`), เต็มจริงทิ้งรายการใหม่ (`storeDropped`) | ดื่ม/เติมน้ำเก็บทุกครั้ง |
| gateway รีบูต | คิว flash อยู่รอด, ยอดดื่มวันนี้/ดื่มล่าสุดคืนจาก NVS หลังได้ NTP | `gw_up_s` ลดลงใน Firebase |
| node รีบูต | `boot_id` ใหม่, `seq` เริ่ม 1, ACK ของรอบเก่าถูกทิ้ง | คิว RAM ของ node หาย |
| LINE ส่งพลาด | ลองใหม่หลัง 1 นาที ≤ 3 ครั้ง, ไม่นับโควตา | — |
| ข้อความ LINE ล้าสมัย | ก่อนส่งเช็กว่าดื่มไปแล้ว / ธงลง / ช่วงเงียบ → ยกเลิก | ไม่เตือนหลังดื่มแล้ว |
| e-stop (ปุ่ม GPIO33) | ISR ตั้ง `estop`, servoTask หยุดพัลส์, ห้ามยกธง | Serial `c` ปลด |
| กำลัง OTA gateway | `otaActive` → netTask พัก HTTPS, servo หยุด | node เก็บข้อมูลในคิวแล้วส่งซ้ำหลังรีบูต |
| node brownout | loop watchdog รีเซ็ต, สถิติรีเซ็ต/ACK เก็บใน NVS | อ่านได้ทาง Serial ตอนบูต |

---

## 7. หลาย node และ node จำลอง

- **node 1** (`PRIMARY_NODE_ID`): ผ่าน DrinkDetector + AI + ธง + LINE, ยอดดื่มจำข้ามรีบูต
- **node อื่น (2, 3, …)** ทั้งจริงและจำลอง: แยก DrinkDetector ต่อ node (สูงสุด 6 node) ใช้ค่าห้องของ gateway
  อัปขึ้น `/latest/<id>`, `/readings`, `/drinks`, `/refills` พร้อม `node_id` แต่ไม่ต่อ AI/ธง/LINE
- **node จำลอง** (`simTask`, Serial `f` เปิด/ปิด) สร้าง `NodeMsg` ปลอมแล้วใส่ `rxQueue` เดียวกับ ESP-NOW
  จึงผ่านเส้นทางเดียวกับของจริงทุกขั้น ยกเว้นไม่ตอบ ACK (ไม่มีวิทยุ) ข้อมูลติด `sim: true`
- Dashboard ฟัง `/latest` ทั้งก้อน แสดงรายชื่อ node พร้อมจุดเขียว/แดงตาม online แล้วกรอง `/drinks`, `/readings` ตาม `node_id` ที่เลือก

---

## 8. Dashboard flow

```mermaid
sequenceDiagram
  participant U as ผู้ใช้ (browser)
  participant H as Firebase Hosting
  participant A as Firebase Auth
  participant DB as Firebase RTDB

  U->>H: GET / (index.html, app.js)
  H-->>U: หน้าเว็บ + /__/firebase/init.json (config)
  U->>A: signInWithEmailAndPassword
  A-->>U: ID token (SDK จัดการ refresh เอง)
  U->>DB: onValue(".info/serverTimeOffset")
  U->>DB: onValue("/latest")
  U->>DB: query /drinks, /refills (orderByChild ts, 7 วัน)
  U->>DB: query /readings (orderByChild ts, ตั้งแต่ 00:00 วันนี้, หน้า Sensors)
  DB-->>U: push ทุกครั้งที่ gateway เขียน (realtime)
  Note over U: ts ของ /latest/node เก่ากว่า 30 s (เทียบเวลา server) → DEVICE OFFLINE
```

สิทธิ์ (`firebase/database.rules.json`): อ่านได้เมื่อ `auth != null`, เขียนได้เฉพาะ uid ของ gateway
ดังนั้น dashboard อ่านอย่างเดียว ส่วนการสั่ง actuator ทำที่ gateway ตามผล AI (closed loop อยู่ใน gateway ไม่ผ่าน cloud)

---

## 9. OTA (E6)

| | Gateway | Node |
|---|---|---|
| hostname | `smartcoaster-gw` | `smartcoaster-node1` |
| เปิดเมื่อ | WiFi ต่อติด และมี `OTA_PASSWORD` (task แยก `otaTask`) | `NODE_OTA = 1`, ต่อ WiFi ติดตอนบูต |
| ระหว่างอัป | พัก HTTPS/LINE, หยุดเซอร์โว | ปิด loop WDT, หยุดส่งข้อมูล (คิว RAM หายตอนรีบูต) |
| ล้มเหลว | ทำงานต่อด้วยโค้ดเดิม | ทำงานต่อด้วยโค้ดเดิม |

รายละเอียดขั้นตอน: `docs/ota-e6.md` · ความปลอดภัย: `docs/security-e5.md` · หลาย node: `docs/multi-node.md`
