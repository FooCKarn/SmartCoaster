# รันยาว 24 ชม. บน powerbank (T07) — log ออนไลน์ + กันล่ม

อัปเดต 5 ธ.ค. 2026 ต่อจาก PR #59 (token backoff, คิว flash 900 KB, reconnect 10 นาที / restart 30 นาที)

## ดูอะไรได้ออนไลน์ (ไม่ต้องเสียบคอม)

เปิด `dashboard/system.html` (เมนู **System log**) ต้องล็อกอินที่หน้า Hydration ก่อน

| path | ใครเขียน | ความถี่ | ใช้ดูอะไร |
|---|---|---|---|
| `/status/gw` | gateway | ทุก 1 นาที | gateway ยังอยู่ไหม, heap, Wi-Fi, Firebase ok/fail, คิว flash, error ล่าสุด, node ที่เห็นล่าสุดกี่วิก่อน |
| `/status/node1` | gateway (จาก NodeDiag) | ทุก 5 นาที + 20 วิหลัง node บูต | node บูตเพราะอะไร, brownout/watchdog/panic สะสม, รอบก่อนรันได้นานเท่าไร, ACK ล่าสุด |
| `/logs/<เวลา>-g<n>` | gateway | ตอนมีเหตุการณ์ | บูต, Wi-Fi หลุด/กลับ/เปลี่ยนช่อง, error cloud, heal, NTP, คิว flash ใกล้เต็ม, node เงียบ/กลับมา/บูตใหม่, LINE |

- เน็ตล่ม: log เข้าคิว flash เหมือน readings แล้วขึ้นทีหลัง (เวลาถูกต้อง)
- รีเซ็ตเพราะ watchdog / panic / รีสตาร์ตตัวเอง: 6 บรรทัดสุดท้ายก่อนรีเซ็ตขึ้น `/logs` เป็น "ก่อนรีเซ็ต ..." (ไฟดับจริงจะไม่มี เพราะ RTC RAM หาย แต่บูตใหม่จะขึ้น `POWERON`)
- gateway เงียบเกิน 3 นาทีบนหน้า System log = ดับ (powerbank ตัด?) หรือค้าง หรือเน็ตหลุด

## Fallback ที่เพิ่ม

| เคส | ทำอะไร |
|---|---|
| netTask ค้าง (TLS handshake ไม่จบ) | TLS handshake timeout 15 วิ + loop() เฝ้า: netTask ไม่ขยับ 3 นาที → รีสตาร์ต (log: `net-stuck at <ขั้น>`) |
| loop ค้าง | `enableLoopWDT()` 5 วิ |
| heap รั่ว | free < 24 KB นาน 5 นาที **และ** ส่ง Firebase ไม่ได้ ≥ 5 นาที → รีสตาร์ต, < 40 KB → log เตือน |
| แถวเสียในคิว flash (Firebase ตอบ 400 ทุกครั้ง) | ข้ามแถวนั้น (เดิมคิวค้างที่แถวเดียวตลอดไป ข้อมูลใหม่ก็เข้า flash ไม่ขึ้น cloud) |
| บูตตอนเน็ตล่ม ไม่ได้เวลา NTP | ลอง SNTP ใหม่ทุก 5 นาที แถวที่เก็บระหว่างนั้นจำ millis ไว้แล้วแปลงเป็นเวลาจริงตอนส่ง (คนละบูต → `ts_unsync:true`) |
| router เปลี่ยนช่อง Wi-Fi | gateway log `ช่อง Wi-Fi เปลี่ยน`; node ไม่ได้ ACK 10 นาที → รีบูตต่อ Wi-Fi ใหม่ (ถ้ารอบก่อนก็เพราะเหตุนี้ รอ 30 นาที กันรีบูตวน) |
| node ดับ / ไกลไป | gateway log เมื่อเงียบ 2 นาที, ส่ง LINE เมื่อเงียบ 10 นาที (1 ครั้ง/เหตุการณ์, ไม่เกิน 3/วัน, ปิดใน VIDEO_MODE) |

ตั้งค่าได้ที่หัวไฟล์ `gateway/gateway.ino` (หา `5 ธ.ค.: กันล่มตอนรันยาว`) และ `node/node.ino` (`DIAG_EVERY_MS`, `NOACK_RESTART_MS`)

## เช็คก่อนเริ่มเทส (ประมาณ 20 นาที)

1. แฟลช **ทั้ง node และ gateway** (msg.h มี `NodeDiag` ใหม่ ถ้าแฟลชตัวเดียว ระบบยังทำงานได้แต่จะไม่มี `/status/node1`)
2. Serial ของ gateway ต้องเห็น `[LOG I] gateway boot: ...` และ `[LOG I] Wi-Fi ต่อแล้ว ...` และ `[LOG I] node1 เริ่มส่ง ...`
3. เปิด System log: ภายใน 1–2 นาทีต้องเห็นการ์ด Gateway เป็น **ออนไลน์** และมีแถวใน Log, หลัง 20 วิการ์ด Node ต้องมี diag
4. ทดสอบเน็ตล่ม: ปิด hotspot 2 นาทีแล้วเปิด → Log ต้องมี `Wi-Fi หลุด` / `Wi-Fi ต่อแล้ว` และ `flash queue ส่งหมดแล้ว`
5. ทดสอบไฟดับ: ถอดสาย gateway 10 วิแล้วเสียบ → Log มี `gateway boot: POWERON`, ถ้าถอด node เกิน 2 นาที → `node1 เงียบ`
6. **powerbank**: เสียบบอร์ดกับ powerbank ที่จะใช้จริงทิ้งไว้ 30 นาที แล้วดูว่า `/status/gw` ยังอัปเดต (ถ้า powerbank ตัดไฟเองเพราะกระแสต่ำ ให้เปิดโหมดกระแสต่ำของ powerbank (หลายรุ่นกดปุ่ม 2 ครั้ง) หรือเปลี่ยนรุ่น)
7. เช็คค่า heap ใน System log ช่วงแรก ถ้า `free` ปกติต่ำกว่า 40 KB จะมี log เตือนทุกชั่วโมง (ไม่รีสตาร์ตถ้ายังส่งได้)
