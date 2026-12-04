// node/secrets.example.h
// คัดลอกไฟล์นี้เป็น node/secrets.h แล้วใส่ค่าจริง (secrets.h อยู่ใน .gitignore แล้ว ห้าม commit)
// ใช้ WiFi ตัวเดียวกับ gateway/secrets.h → node ได้ช่อง WiFi เดียวกับ gateway อัตโนมัติ (ESP-NOW ต้องอยู่ช่องเดียวกัน)
#pragma once
#define WIFI_SSID    "your-hotspot-name"       // ต้องตรงกับ gateway, 2.4 GHz
#define WIFI_PASS    "your-hotspot-password"

// ---- E6: OTA อัปเดต firmware node ผ่าน WiFi (ดู docs/ota-e6.md) ----
// ใช้รหัสเดียวกับ gateway ก็ได้  ว่าง/ไม่มีบรรทัดนี้ = ปิด OTA (node ไม่ต่อ WiFi ใช้ ESP-NOW อย่างเดียวเหมือนเดิม)
#define OTA_PASSWORD "change-me"
