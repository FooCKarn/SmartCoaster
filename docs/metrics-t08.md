# T08: วัด metrics อย่างน้อย 3 ตัว

คะแนน: 1 คะแนนต่อ metric (สูงสุด 3) + 1 ถ้าวัดซ้ำแล้วรายงาน mean/min/max

| # | Metric | ใครวัด | วัดจาก |
|---|---|---|---|
| 1 | Packet delivery rate (PDR) | อัตโนมัติ | `seq` + `boot_id` ใน `/readings` |
| 2 | Uptime | อัตโนมัติ | เวลา `ts` ใน `/readings`, `boot_id`, `gw_up_s` |
| 3 | Latency node → gateway → Firebase | อัตโนมัติ | `srv_ts - ts` ใน `/readings` + `[LAT]` ใน Serial ของ gateway |
| 4 | ความแม่นของ load cell | ทีม | ตาชั่งครัว 5 น้ำหนัก × 3 รอบ |
| 5 | ความแม่นการตรวจจับการดื่ม | ทีม | ดื่มจริง 20 ครั้ง |

ทุกตัวสรุปเป็นตาราง mean / min / max ด้วย `tools/metrics.py` (Python 3 ไม่ต้องลงไลบรารีเพิ่ม)

## 1. อัปโหลด firmware เวอร์ชันนี้ก่อน

gateway (`gateway/gateway.ino`) เพิ่มสิ่งเหล่านี้:

- ทุก reading ใน Firebase มี field ใหม่
  - `boot_id` รอบบูตของ node ใช้แยก seq ตอนคำนวณ PDR
  - `gw_up_s` gateway เปิดมากี่วินาที (ค่าลดลง = gateway รีบูต)
  - `srv_ts` เวลาที่ Firebase บันทึกจริง (server ใส่เอง)
- Serial ของ gateway พิมพ์ `[LAT]` ทุกครั้งที่ส่งค่าสดขึ้น Firebase สำเร็จ
  ```
  [LAT] node→gw 12 ms | gw→Firebase 412 ms (HTTPS 398) | รวม 424 ms
  ```
- พิมพ์ `s` ใน Serial Monitor ของ gateway จะเห็น mean/min/max ตั้งแต่บูต
  ```
  [LAT] สรุป latency ตั้งแต่บูต (T08):
    node→gateway (age_ms): n=120  mean=9  min=0  max=40 ms
    gateway→Firebase: n=120  mean=430  min=310  max=1210 ms
    เฉพาะ HTTPS (gateway→Firebase): n=120  mean=415  min=300  max=1190 ms
    node→Firebase รวม: n=120  mean=439  min=318  max=1225 ms
  ```

node 2, 3 ขึ้นไป (node จริงหรือ node จำลองใน `gateway/sim_nodes.h`) ก็มี `boot_id`, `gw_up_s`, `srv_ts` เหมือนกัน
แต่ node จำลองไม่นับใน `[LAT]` เพราะไม่ได้ส่งผ่านวิทยุจริง

node (`node/node.ino`) พิมพ์ `[RTT]` ใต้บรรทัด seq ทุก 5 วิ
เป็นเวลาไป-กลับ ส่ง ESP-NOW → ได้ ACK จาก gateway (ใช้อธิบายช่วง node → gateway)
```
[RTT] last=6 ms  mean=7  min=4  max=18 ms  (n=240)
```
node ไม่ต้องอัปใหม่ก็ได้ ถ้าไม่ต้องการค่า RTT (ข้อความ ESP-NOW ไม่ได้เปลี่ยน)

ความหมายของ latency แต่ละช่วง

| ช่วง | คำนวณ |
|---|---|
| node → gateway | `age_ms` = node วัดค่า → ส่งสำเร็จ (ค่าสดปกติ 0–40 ms) บวกเวลาบนอากาศ ≈ RTT/2 |
| gateway → Firebase | `srv_ts - ts - age_ms` = รอคิวใน gateway + HTTPS |
| รวม node → Firebase | `srv_ts - ts` |

`ts` มาจากนาฬิกา gateway (NTP) ส่วน `srv_ts` มาจากนาฬิกา Firebase คลาดกันได้หลักสิบ ms
ค่าที่ค้างในคิวตอนเน็ตล่ม (age > 15 วิ หรือส่งขึ้นช้ากว่า 30 วิ) ไม่นับเป็น latency แต่สคริปต์บอกจำนวนแยกไว้

## 2. เก็บข้อมูลระบบ (PDR / uptime / latency)

1. ปิด `VIDEO_MODE` (ตั้งเป็น 0) แล้วอัป gateway เวอร์ชันนี้
2. เปิด node + gateway ทิ้งไว้ (ใช้รอบรัน 24 ชม. ของ T07 ได้เลย) จดเวลาเริ่ม-จบ
3. Firebase console → Realtime Database → ⋮ → **Export JSON** ได้ไฟล์ เช่น `smartcoaster-export.json`
4. รัน
   ```
   python tools/metrics.py --firebase smartcoaster-export.json --html metrics.html
   ```
   ถ้าต้องการเฉพาะช่วงรัน 24 ชม.
   ```
   python tools/metrics.py --firebase smartcoaster-export.json --since "2026-12-05 14:00" --until "2026-12-06 14:00" --html metrics.html
   ```

ตัวเลือกอื่น

| ตัวเลือก | ใช้ทำอะไร |
|---|---|
| `--no-demo` | ไม่นับข้อมูลที่อัดตอน `VIDEO_MODE` (`demo:true`) |
| `--node 1` | นับเฉพาะ node_id นี้ |
| `--include-sim` | นับข้อมูล node จำลอง 2, 3 (`sim:true`) ด้วย ค่าเริ่มไม่นับ เพราะไม่ใช่ข้อมูลจริง |
| `--run-gap 30` | ไม่มีข้อมูลเกิน 30 นาที = ปิดเครื่อง/คนละรอบทดสอบ ไม่นับเป็น downtime (ค่าเริ่ม 30, ใส่ 0 = นับทั้งช่วงเป็นรอบเดียว) |

วิธีคิดของสคริปต์

- **PDR** แยกตามรอบบูตของ node: ควรได้ = seq สุดท้าย - seq แรก + 1, ได้ = seq ที่ไม่ซ้ำใน Firebase
  ข้อมูลเก่าที่ยังไม่มี `boot_id` แยกรอบจาก seq ที่ย้อนกลับไปเริ่มใหม่
  mean/min/max คิดจากทุกรอบบูตที่ส่งอย่างน้อย 12 แพ็กเก็ต (1 นาที) และแยกรายวันให้ด้วย
- **Uptime** = นาทีที่มีข้อมูลจาก node อย่างน้อย 1 ค่า / นาทีทั้งหมดของรอบทดสอบ
  บอกช่วงที่หยุดเกิน 60 วิ, จำนวนครั้งที่ node รีบูต (จาก `boot_id`) และ gateway รีบูต (จาก `gw_up_s`)
  mean/min/max คิดจากแต่ละรอบทดสอบที่ยาวอย่างน้อย 10 นาที
- **Latency** mean / min / max / median / p95 ของค่าสดทุกแพ็กเก็ต และแยกรายวัน

## 3. ทีมวัด: ความแม่นของ load cell

1. คัดลอก `tools/templates/loadcell_accuracy.csv` ไปกรอก (เปิดด้วย Excel ได้)
2. เตรียมของ 5 น้ำหนัก เช่น แก้วเปล่า, แก้ว + น้ำ 100/200/300 ml, ขวดน้ำ 500 ml
3. ชั่งตาชั่งครัวก่อน กรอก `ref_g` และเปลี่ยนชื่อใน `item`
4. วางบนแท่น รอค่านิ่ง ~5 วิ อ่านน้ำหนักจาก Serial ของ node (`w=... g`) หรือหน้า Sensors ของ dashboard กรอก `coaster_g`
5. ยกออก วางใหม่ ทำครบ 3 รอบต่อน้ำหนัก (`round` 1–3)

| item | ref_g | round | coaster_g | note |
|---|---|---|---|---|
| แก้วเปล่า | 185.0 | 1 | 186.2 | |

## 4. ทีมวัด: ความแม่นการตรวจจับการดื่ม

1. คัดลอก `tools/templates/drink_detection.csv` ไปกรอก
2. ก่อนดื่มแต่ละครั้ง ชั่งแก้วบนตาชั่งครัว ดื่ม แล้วชั่งอีกครั้ง `actual_ml` = น้ำหนักที่ลดลง (g ≈ ml)
3. วางแก้วกลับบนแท่น รอ ~15 วิ ดูใน Serial ของ gateway ว่าขึ้น `[DRINK] ดื่ม xx ml` ไหม
   - ขึ้น: `detected` = 1, `detected_ml` = xx
   - ไม่ขึ้น: `detected` = 0, เว้น `detected_ml`
4. ทำ 20 ครั้ง ลองทั้งจิบน้อย (~20 ml) และดื่มเยอะ (~150 ml)
5. ถ้าระบบนับว่าดื่มทั้งที่ไม่ได้ดื่ม (เช่น เอาของวางทับ) เพิ่มแถว เว้น `actual_ml` ใส่ `detected` = 1 สคริปต์จะนับเป็นจับผิด

สคริปต์ให้ detection rate (จับได้กี่ %), precision และ ml ที่ต่างจากจริง mean/min/max

## 5. รวมทุกอย่างเป็นรายงานเดียว

```
python tools/metrics.py --firebase smartcoaster-export.json --loadcell lc.csv --drinks dr.csv --html metrics.html
```

ท้ายรายงานมีตาราง "สรุป metrics" (ค่ารวม, mean, min, max) เอาไปใส่ report (T13) และ slides (T14) ได้เลย
ไฟล์ export มีข้อมูลจริงของผู้ใช้ อย่า commit ขึ้น repo
