# หลาย node (Scalability): node จริง 1 + จำลอง 2

gateway รับได้หลาย node และแยกข้อมูลตาม `node_id` ตั้งแต่ gateway ถึง Firebase และ dashboard
ตอนนี้มี node จริง 1 ตัว (`NODE_ID = 1` ใน `node/node.ino`) และจำลองเพิ่ม node 2, 3 ด้วยโค้ดใน gateway

## node 1 กับ node อื่นต่างกันตรงไหน
| | node 1 (coaster จริงบนโต๊ะ) | node อื่น (2, 3, ... จริงหรือจำลอง) |
|---|---|---|
| นับการดื่ม / ยอดวันนี้ | ใช่ (จำข้ามรีบูตใน flash) | ใช่ แยกต่อ node (อยู่ใน RAM รีบูตแล้วเริ่มนับใหม่) |
| AI ประเมินความเสี่ยง, ป้าย, เซอร์โว, LINE | ใช่ | ไม่มี (เซอร์โว/LINE ผูกกับ coaster บนโต๊ะ gateway) |
| ค่าห้อง (อุณหภูมิ, ความชื้น, เสียง) | DHT11/KY-038 ของ gateway | ใช้ค่าของ gateway เหมือนกัน (gateway มีเซนเซอร์ชุดเดียว) |
| อัปขึ้น Firebase | `/latest/1` + `/readings` `/drinks` `/refills` | `/latest/<id>` + `/readings` `/drinks` `/refills` (ทุกเอกสารมี `node_id`) |

node ที่ id ไม่ใช่ 1 รวมถึง node จริงตัวที่ 2 ที่ส่งผ่าน ESP-NOW เข้ามา จะถูกแยกสถานะอัตโนมัติโดยไม่ต้องแก้ gateway
(ตั้ง `NODE_ID` ใน `node/node.ino` เป็น 2 แล้วอัป) รองรับพร้อมกัน 6 node (`MAX_EXTRA_NODES`)

## เปิด node จำลอง
สร้างแพ็กเก็ตปลอมแล้วใส่คิวเดียวกับที่รับจาก ESP-NOW ผ่าน `nodeTask` → Firebase เส้นทางเดียวกับ node จริงทุกอย่าง
(ไม่ผ่านวิทยุ จึงไม่ตอบ ACK)

- เปิดตอนรัน (ไม่ต้องอัปโหลดใหม่): พิมพ์ `f` ใน Serial Monitor เปิด/ปิด node 2, 3
- เปิดตั้งแต่บูต: ใส่ `#define SIM_NODES 2` เหนือ `#include` บนสุดของ `gateway/gateway.ino` (หรือ `-DSIM_NODES=2`)
- ข้อมูลจำลองติด `sim: true` ใน `/readings` `/latest` `/drinks` `/refills` และ `ai/train.py` ไม่เอาไปเทรน

พฤติกรรมของ node จำลอง (`gateway/sim_nodes.h` ส่งค่าทุก 5 วินาทีเท่า node จริง):
| node | รอบ | ดื่มครั้งละ | หมายเหตุ |
|---|---|---|---|
| 2 | 4 นาที | ~30 ml | วางแก้วนิ่ง, ยกแก้ว 10 วิ, วางกลับน้ำลด, เหลือน้อยกว่า 100 g แล้วเติมน้ำเต็ม |
| 3 | 8 นาที | ~40 ml | แบบเดียวกัน |

DrinkDetector ตัวเดียวกับของจริงนับการดื่มจากน้ำหนัก ทดสอบบนคอมแล้ว (1 ชม.: node 2 ดื่ม 13 ครั้ง เติมน้ำ 1 ครั้ง, node 3 ดื่ม 6 ครั้ง เติมน้ำ 1 ครั้ง)

## Firebase
```
/latest/1, /latest/2, /latest/3   ค่าล่าสุดแยกตาม node (dashboard ใช้แสดงการ์ด)
/readings/<ts>-<node>-<seq>       ทุกค่าที่ gateway ได้รับ มี node_id
/drinks/<key>, /refills/<key>     มี node_id
```
เปลี่ยนจากเดิมที่ `/latest` เป็นก้อนเดียว ข้อมูลเก่าที่ค้างอยู่ใน `/latest` (field ตรง ๆ เช่น `ts`, `weight_g`) dashboard ข้ามให้ แต่ควรลบทิ้งครั้งเดียวใน Firebase console (เปิด `/latest` แล้วลบ field ที่ไม่ใช่ตัวเลข 1, 2, 3) กฎ `database.rules.json` ไม่ต้องแก้

## Dashboard
มี dropdown เลือก node มุมบนซ้าย ทั้งหน้า Hydration และ Sensors
- รายชื่อมาจาก `/latest` ป้าย `(sim)` = node จำลอง, `offline` = ไม่มีข้อมูลใหม่เกิน 30 วินาที
- เลือกแล้วจำไว้ในเบราว์เซอร์ หรือเปิดตรงด้วย `index.html?node=2`
- กราฟ ยอดดื่ม รายการดื่ม/เติมน้ำ สถานะ Online/Offline เปลี่ยนตาม node ที่เลือก
- node 2, 3 ไม่มี `ai_p` การ์ด AI จึงขึ้นความเสี่ยงจากสัดส่วนน้ำที่ดื่มเทียบเป้า 2,000 ml และการ์ดป้าย/LINE ขึ้น "System ready" ตลอด (node เหล่านี้ไม่มีป้าย/LINE)

## ลองหลังอัป
1. อัป `gateway.ino` (ตอนนี้ `VIDEO_MODE 0`) เปิด Serial พิมพ์ `f` ต้องเห็น `[SIM] node จำลอง เปิด (node 2, 3)`
2. รอ ~4 นาที ต้องเห็น `[NODE 2 sim] ดื่ม 30 ml (วันนี้ ... ml)` และพิมพ์ `s` จะเห็นสถานะ node 2, 3
3. Firebase console: `/latest` ต้องมี key `1`, `2`, `3`
4. Dashboard: เลือก Node 2 / Node 3 ยอดวันนี้และรายการดื่มต้องแยกกัน ไม่ปนกับ node 1
