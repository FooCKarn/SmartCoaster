# E6: อัปเดต firmware ผ่าน WiFi (OTA) — gateway และ node

gateway ใช้ `ArduinoOTA` (มากับ esp32 core ไม่ต้องลง library เพิ่ม) ทำงานใน FreeRTOS task `ota`
แยกจาก task อื่น ระหว่างกำลังรับ firmware ใหม่ gateway จะพักส่ง Firebase/LINE และหยุดเซอร์โว
ส่วน ESP-NOW ยังรับต่อได้ และ node เก็บข้อมูลในคิวของตัวเองแล้วส่งซ้ำหลัง gateway รีบูต (E4)
มีรหัสผ่านกันคนอื่นอัปโค้ดเข้าบอร์ด รหัสเก็บใน `gateway/secrets.h` (ไม่ถูก commit)

node ก็มี OTA แล้ว (เปิดตลอดที่บอร์ดตื่นอยู่) ดูหัวข้อ [OTA ของ node](#ota-ของ-node-แท่นวางแก้ว) ด้านล่าง

## ครั้งแรก: อัปผ่าน USB 1 ครั้ง
1. เปิด `gateway/secrets.h` เพิ่มบรรทัด (ตั้งรหัสเอง)
   ```c
   #define OTA_PASSWORD "รหัสที่ตั้งเอง"
   ```
2. Arduino IDE → Tools → **Partition Scheme** ต้องเป็นแบบที่มี OTA เช่น
   **Default 4MB with spiffs (1.2MB APP/1.5MB SPIFFS)**
   (ห้ามใช้ "Huge APP (3MB No OTA)" เพราะไม่มีที่ให้ OTA ถ้าเปลี่ยน scheme คิว offline ใน flash จะถูกฟอร์แมตใหม่ 1 ครั้ง)
3. เลือก Port เป็น USB (COMx / /dev/ttyUSBx) แล้วกด Upload ตามปกติ
4. เปิด Serial Monitor ต้องเห็น
   ```
   [OTA] พร้อม: เลือก Port "smartcoaster-gw at 192.168.x.x" ใน Arduino IDE
   ```

## ครั้งต่อไป: อัปผ่าน WiFi
1. คอมต้องต่อ WiFi/hotspot **วงเดียวกับ gateway**
2. ถอดสาย USB ได้ (เสียบไฟเลี้ยงอย่างเดียวก็พอ) ปิด-เปิด Arduino IDE ถ้า port ยังไม่ขึ้น
3. Tools → Port → หัวข้อ **Network ports** → เลือก `smartcoaster-gw at 192.168.x.x`
4. กด Upload → IDE ถามรหัส ใส่ `OTA_PASSWORD` → รอจนขึ้น Done uploading บอร์ดรีบูตเองเข้าโค้ดใหม่

## ถ้าไม่เจอ network port
- hotspot มือถือบางรุ่นบล็อก mDNS → ใช้ IP ตรง ๆ แทน (ดู IP จาก Serial Monitor หรือ `[OTA] พร้อม`)
  - PlatformIO: `pio run -e gateway -t upload --upload-port 192.168.x.x` และใส่ `upload_flags = --auth=รหัส`
  - หรือใช้ `espota.py -i 192.168.x.x -a รหัส -f gateway.ino.bin` (อยู่ในโฟลเดอร์ tools ของ esp32 core)
- Windows: ถ้า Firewall เด้งถาม ให้ Allow (IDE ต้องรับการเชื่อมต่อกลับจากบอร์ด)
- Serial ขึ้น `[OTA] ล้มเหลว: รหัสผ่านผิด` → รหัสใน IDE ไม่ตรง `secrets.h` ที่อยู่ในบอร์ดตอนนี้
- `[OTA] ล้มเหลว: เริ่มไม่ได้` → Partition Scheme ไม่มี OTA กลับไปทำขั้นตอนครั้งแรกใหม่
- ขึ้น `[OTA] ปิดอยู่` → ยังไม่ได้ใส่ `OTA_PASSWORD` ใน `secrets.h`

## ไล่หาสาเหตุ: "Authenticating... OK" แล้ว "No response from device"
ข้อความนี้แปลว่า **รหัสผ่านถูกแล้ว** แต่บอร์ดไม่ได้ต่อ TCP กลับมาหาคอม (ขั้นที่บอร์ดต้องดึงไฟล์จากคอม)
มี log ช่วย (`ota_debug.h` อยู่ทั้งใน gateway/ และ node/) ดูได้ทาง Serial Monitor ผ่าน USB ระหว่างกด Upload แบบ OTA

| Serial ขึ้นว่า | แปลว่า | ทำอะไรต่อ |
|---|---|---|
| ไม่มีอะไรขึ้นเลย / บอร์ดรีบูต | บอร์ดค้างหรือล่ม หรือคุยกับบอร์ดผิดตัว | ดู `[OTA-DBG] ... บูตเพราะ:` และ `IP ของ ... ตอนนี้ =` ว่า IP ตรงกับที่เลือกใน Port ไหม |
| `code 1` (BEGIN) | จองพื้นที่ flash ไม่ได้ | ดูบรรทัด `ช่องถัดไปสำหรับ OTA` ตอนบูต → Partition Scheme |
| `ขั้น 1-2 ผ่าน` แล้ว `code 2` (CONNECT) | บอร์ดต่อเข้าคอมไม่ได้ = **ฝั่งคอมบล็อก** | antivirus / VPN / Hyper-V, WSL adapter / network เป็น Public → ใช้คำสั่ง `P` ทดสอบ |
| `code 3` (RECEIVE) | ข้อมูลขาดกลางทาง | RSSI ต่ำ หรือไฟตก วางใกล้มือถือ เสียบ USB |

คำสั่ง Serial (พิมพ์แล้ว Enter):
- `o` = สถานะ OTA ตอนนี้ (WiFi, IP, RSSI, heap, handle() ห่างสุดกี่ ms)
- `P<IP คอม>:8000` = ให้บอร์ดลองต่อ TCP ไปหาคอม ก่อนพิมพ์ให้คอมรัน `python -m http.server 8000`
  (Windows จะถาม firewall ให้ Allow) ต่อได้ = เส้นทางบอร์ด→คอมไม่มีปัญหา, ต่อไม่ได้ = คอมหรือ hotspot บล็อก

ถ้าคอมมีหลาย network adapter (`ipconfig` เห็น VPN, vEthernet, VirtualBox) ปิดตัวที่ไม่ใช้ หรืออัปด้วย espota เอง
แล้วบังคับ IP ฝั่งคอม: `espota.exe -i <IP บอร์ด> -I <IP คอมใน hotspot> -a <รหัส> -f <ไฟล์.bin> -d -r`
(`-d` = พิมพ์ log ละเอียด, ไฟล์ .bin ได้จาก Sketch → Export Compiled Binary)

## หลักฐานสำหรับ final
อัดคลิปสั้น: แก้ข้อความสักบรรทัด (เช่นเลขเวอร์ชันใน `Gateway ready`) → เลือก network port → Upload
→ Serial (ผ่าน USB อีกเครื่อง หรือดูจาก dashboard ที่ยังได้ข้อมูล) ขึ้น `[OTA] 10% ... 100%` แล้วรีบูตเข้าโค้ดใหม่

## OTA ของ node (แท่นวางแก้ว)

node ต่อ WiFi/hotspot **ตัวเดียวกับ gateway** แล้วเปิด ArduinoOTA ค้างไว้ตลอด (ชื่อ `smartcoaster-node1`)
ผลพลอยได้: node ได้ช่อง WiFi ตรงกับ gateway เอง ไม่ต้องแก้ `WIFI_CHANNEL` เวลาเปลี่ยน hotspot
ESP-NOW ยังส่งหา gateway ตรง ๆ เหมือนเดิม (ไม่ได้ผ่าน router)

### ครั้งแรก: อัปผ่าน USB 1 ครั้ง
1. คัดลอก `node/secrets.example.h` เป็น `node/secrets.h` ใส่ `WIFI_SSID` / `WIFI_PASS` **ตัวเดียวกับ** `gateway/secrets.h` และตั้ง `OTA_PASSWORD`
2. Partition Scheme ต้องมี OTA (ค่า Default 4MB ใช้ได้) เหมือน gateway
3. **ถอด jumper แบต (VBAT+) ออกก่อนเสียบ USB** แล้ว Upload ผ่าน USB ตามปกติ
4. Serial Monitor ต้องเห็น
   ```
   [WiFi] OK IP=192.168.x.x ช่อง N (ต้องตรงกับที่ gateway พิมพ์)
   [OTA] พร้อม: เลือก Port "smartcoaster-node1 at 192.168.x.x" ใน Arduino IDE
   Node 1 ready on channel N (boot_id=...)  OTA on
   ```

### ครั้งต่อไป: อัปผ่าน WiFi
ถอด USB ใส่ jumper แบตกลับ → Tools → Port → `smartcoaster-node1 at 192.168.x.x` → Upload → ใส่ `OTA_PASSWORD`
ระหว่างรับ firmware ไฟ LED น้ำเงินจะติดค้าง (ปกติ 20-40 วิ) เสร็จแล้วบอร์ดรีบูตเอง
ค่าที่ค้างในคิว (E4) ตอนนั้นจะหายไปไม่กี่ค่า เพราะคิวอยู่ใน RAM

### ถ้า node ต่อ WiFi ไม่ติด
รอ 10 วิแล้วทำงานต่อแบบเดิม (ESP-NOW ช่อง `WIFI_CHANNEL`) ไม่มี OTA รอบนั้น กด EN/รีบูตเพื่อลองใหม่
ไม่มี `node/secrets.h` หรือ `OTA_PASSWORD` ว่าง = ปิด OTA เช่นกัน

### เรื่องไฟของ node (สำคัญ)
- ตอนต่อ WiFi และระหว่างรับ OTA กระแสพุ่งสูงกว่าส่ง ESP-NOW อย่างเดียว ด้วยแบต 18650 → MT3608 อาจไฟตก (BROWNOUT) ได้
  ดูจาก `node debug` ตอนบูต ถ้า `รอบก่อนไปถึงขั้น: 1` / BROWNOUT เพิ่มขึ้น = ไฟไม่พอตอนต่อ WiFi
- **แนะนำอัป OTA ตอนเสียบ USB หรือแบตเต็ม** ถ้าไฟตกกลางอัปโหลด บอร์ดจะบูตโค้ดเดิม (ESP32 สลับ partition เฉพาะตอนรับครบและตรวจผ่าน) ไม่พัง แค่อัปใหม่
- ตอนเดโมด้วยแบต ถ้ารีเซ็ตวน ให้ปิด OTA: ใส่ `#define NODE_OTA 0` บนสุดของ `node.ino` (หรือ PlatformIO `-DNODE_OTA=0`) แล้วอัปผ่าน USB
  node จะกลับไปใช้ `WIFI_CHANNEL` คงที่เหมือนเดิม ต้องตั้งให้ตรงกับช่องที่ gateway พิมพ์
- ตอนนี้ node ยังไม่มีโค้ด deep sleep (ปุ่ม D33 ยังเป็นแค่สายไฟ) ถ้าเพิ่มทีหลัง OTA จะใช้ได้เฉพาะตอนตื่น
