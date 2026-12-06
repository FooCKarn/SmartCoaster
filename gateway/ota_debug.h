// ota_debug.h — log ช่วยหาสาเหตุ OTA ล้มเหลว (ใช้ทั้ง gateway และ node: ไฟล์นี้มี 2 สำเนาเหมือนกัน
//               ใน gateway/ และ node/ เพราะ Arduino IDE include ข้ามโฟลเดอร์ sketch ไม่ได้)
//
// ลำดับที่เกิดตอนกด Upload แบบ OTA:
//   1. คอมส่ง "invitation" (UDP) → บอร์ดตอบ AUTH → คอมส่งรหัส → บอร์ดตอบ OK   (IDE ขึ้น "Authenticating... OK")
//   2. บอร์ด Update.begin() จองพื้นที่ flash       ล้มที่นี่ = [OTA] ล้มเหลว code 1 (BEGIN)
//   3. onStart ([OTA] เริ่มรับ...) แล้วบอร์ด "ต่อ TCP กลับไปหาคอม" ที่ IP ของคอม + port สุ่ม
//      ล้มที่นี่ = code 2 (CONNECT) แล้วตามด้วย code 4 (END) — IDE ขึ้น "No response from device"
//      แปลว่าคอมไม่ยอมรับการเชื่อมต่อขาเข้า (firewall/antivirus/VPN/หลาย network adapter)
//   4. รับไฟล์ ([OTA] 10%..100%) → ตรวจ MD5 → รีบูต
//
// คำสั่ง Serial (พิมพ์ใน Serial Monitor แล้ว Enter):
//   o                    = พิมพ์สถานะ OTA ตอนนี้
//   P10.210.82.5:8000    = ให้บอร์ดลองต่อ TCP ไปหาคอม (ฝั่งคอมรัน: python -m http.server 8000)
//                          ต่อได้ = บอร์ดต่อเข้าคอมได้ ปัญหาน่าจะอยู่ที่ IDE/espota, ต่อไม่ได้ = คอม/เครือข่ายบล็อก
#pragma once
#include <esp_heap_caps.h>
#include <WiFi.h>
#include <Update.h>
#include <esp_ota_ops.h>

static uint32_t otaDbgLastHandleMs = 0;   // เรียก ArduinoOTA.handle() ล่าสุดเมื่อไร
static uint32_t otaDbgMaxGapMs     = 0;   // ช่วงห่างมากสุดระหว่าง handle() 2 ครั้ง (ตั้งแต่ heartbeat ก่อน)
static uint32_t otaDbgHandleCount  = 0;
static uint32_t otaDbgStartMs      = 0;   // เวลาที่ onStart ถูกเรียก
static uint32_t otaDbgFails        = 0;   // ล้มเหลวกี่ครั้งตั้งแต่บูต
static int      otaDbgLastErr      = -1;
static IPAddress otaDbgLastIp;

// แปลงสาเหตุการรีเซ็ตเป็นข้อความอ่านง่าย
static const char *otaDbgResetText(esp_reset_reason_t r) {
  switch (r) {
    case ESP_RST_POWERON:  return "POWERON (เพิ่งจ่ายไฟ)";
    case ESP_RST_BROWNOUT: return "BROWNOUT (ไฟตก!)";
    case ESP_RST_EXT:      return "EXT (ปุ่ม EN / เปิด Serial)";
    case ESP_RST_SW:       return "SW (ESP.restart เช่นหลัง OTA สำเร็จ)";
    case ESP_RST_PANIC:    return "PANIC (โปรแกรมล่ม!)";
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT:      return "WATCHDOG (ค้าง!)";
    case ESP_RST_DEEPSLEEP:return "DEEPSLEEP";
    default:               return "อื่นๆ";
  }
}

// แปลงสถานะ Wi-Fi เป็นข้อความ พร้อมคำใบ้สาเหตุ
static const char *otaDbgWifiText(wl_status_t s) {
  switch (s) {
    case WL_CONNECTED:      return "CONNECTED";
    case WL_NO_SSID_AVAIL:  return "NO_SSID (หา hotspot ไม่เจอ)";
    case WL_CONNECT_FAILED: return "CONNECT_FAILED (รหัส WiFi ผิด?)";
    case WL_CONNECTION_LOST:return "CONNECTION_LOST";
    case WL_DISCONNECTED:   return "DISCONNECTED";
    case WL_IDLE_STATUS:    return "IDLE";
    default:                return "?";
  }
}

// เรียกครั้งเดียวตอนบูต: บอกว่ารีบูตเพราะอะไร + partition มีที่ให้ OTA ไหม
static void otaDbgBootInfo(const char *who) {
  const esp_partition_t *run  = esp_ota_get_running_partition();
  const esp_partition_t *next = esp_ota_get_next_update_partition(nullptr);
  uint32_t sketch = ESP.getSketchSize();
  Serial.printf("[OTA-DBG] %s บูตเพราะ: %s\n", who, otaDbgResetText(esp_reset_reason()));
  Serial.printf("[OTA-DBG] build %s %s  โค้ด %lu bytes  heap ว่าง %lu\n", __DATE__, __TIME__,
                (unsigned long)sketch, (unsigned long)ESP.getFreeHeap());
  Serial.printf("[OTA-DBG] รันจาก partition \"%s\" (0x%06lx)  ช่องถัดไปสำหรับ OTA: ",
                run ? run->label : "?", run ? (unsigned long)run->address : 0UL);
  if (!next) {
    Serial.println("ไม่มี! → Partition Scheme ไม่มี OTA (เลือก Default 4MB with spiffs แล้วอัป USB ใหม่)");
  } else {
    Serial.printf("\"%s\" ขนาด %lu bytes%s\n", next->label, (unsigned long)next->size,
                  sketch > next->size ? "  ← เล็กกว่าโค้ด! OTA จะล้ม" : "");
  }
}

// เรียกทุกครั้งก่อน ArduinoOTA.handle(): จับว่ามีอะไรบล็อกนานจน handle() ไม่ได้ถูกเรียกไหม
static void otaDbgNoteHandle() {
  uint32_t now = millis();
  if (otaDbgLastHandleMs) {
    uint32_t gap = now - otaDbgLastHandleMs;
    if (gap > otaDbgMaxGapMs) otaDbgMaxGapMs = gap;
  }
  otaDbgLastHandleMs = now;
  otaDbgHandleCount++;
}

// พิมพ์สถานะ Wi-Fi, heap, uptime และสถิติการเรียก OTA handle()
static void otaDbgPrintStatus(const char *host) {
  wl_status_t ws = WiFi.status();
  Serial.printf("[OTA-DBG] %s WiFi=%s IP=%s GW=%s RSSI=%d ch=%d heap=%lu (ต่ำสุด %lu, ก้อนใหญ่สุด %lu) uptime=%lus\n",
                host, otaDbgWifiText(ws), WiFi.localIP().toString().c_str(),
                WiFi.gatewayIP().toString().c_str(), (int)WiFi.RSSI(), (int)WiFi.channel(),
                (unsigned long)ESP.getFreeHeap(), (unsigned long)ESP.getMinFreeHeap(),
                (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
                (unsigned long)(millis() / 1000));
  Serial.printf("[OTA-DBG] handle() เรียกแล้ว %lu ครั้ง ห่างสุด %lu ms (ควร < 500) ล้มเหลว %lu ครั้ง error ล่าสุด %d  Update กำลังรัน=%s\n",
                (unsigned long)otaDbgHandleCount, (unsigned long)otaDbgMaxGapMs,
                (unsigned long)otaDbgFails, otaDbgLastErr, Update.isRunning() ? "ใช่" : "ไม่");
}

// เรียกบ่อย ๆ (ทุกรอบ loop / otaTask): heartbeat ทุก 60 วิ + บอกทันทีถ้า IP เปลี่ยน/WiFi หลุด
static void otaDbgTick(const char *host) {
  static uint32_t lastBeat = 0;
  static bool wasUp = false;
  bool up = WiFi.status() == WL_CONNECTED;
  IPAddress ip = WiFi.localIP();
  if (up != wasUp) {
    Serial.printf("[OTA-DBG] WiFi %s (%s)\n", up ? "ต่อแล้ว" : "หลุด!", otaDbgWifiText(WiFi.status()));
    wasUp = up;
  }
  if (up && ip != otaDbgLastIp) {
    Serial.printf("[OTA-DBG] IP ของ %s ตอนนี้ = %s  ← ใช้ IP นี้ใน Tools → Port\n", host, ip.toString().c_str());
    otaDbgLastIp = ip;
  }
  if (millis() - lastBeat >= 60000UL) {
    lastBeat = millis();
    otaDbgPrintStatus(host);
    otaDbgMaxGapMs = 0;
  }
}

// เรียกตอน OTA เริ่ม: จดเวลาเริ่มไว้คำนวณว่าล้มหลังเริ่มกี่ ms
static void otaDbgOnStart() {
  otaDbgStartMs = millis();
  Serial.printf("[OTA-DBG] ขั้น 1-2 ผ่าน (รหัสถูก + จองพื้นที่ flash ได้) heap=%lu RSSI=%d → กำลังต่อ TCP กลับไปหาคอม...\n",
                (unsigned long)ESP.getFreeHeap(), (int)WiFi.RSSI());
}

// เรียกตอน OTA ล้มเหลว: นับครั้ง เก็บ error แล้วพิมพ์คำแนะนำตามชนิด error
static void otaDbgOnError(int e) {
  otaDbgFails++;
  otaDbgLastErr = e;
  Serial.printf("[OTA-DBG] error code %d หลังเริ่ม %lu ms  Update: %s  heap=%lu RSSI=%d WiFi=%s\n",
                e, otaDbgStartMs ? (unsigned long)(millis() - otaDbgStartMs) : 0UL,
                Update.errorString(), (unsigned long)ESP.getFreeHeap(), (int)WiFi.RSSI(),
                otaDbgWifiText(WiFi.status()));
  // อธิบายสาเหตุที่น่าจะเป็นของ error แต่ละแบบ
  switch (e) {
    case OTA_BEGIN_ERROR:
      Serial.println("[OTA-DBG] → บอร์ดจองพื้นที่ไม่ได้: ดูบรรทัด \"ช่องถัดไปสำหรับ OTA\" ตอนบูต (Partition Scheme / ขนาดโค้ด)");
      break;
    case OTA_CONNECT_ERROR:
      Serial.println("[OTA-DBG] → บอร์ดต่อ TCP กลับเข้าคอมไม่ได้ = ฝั่งคอมบล็อก (ไม่ใช่บอร์ดพัง)");
      Serial.println("[OTA-DBG]   เช็ค: antivirus ที่มี firewall ของตัวเอง / VPN / Hyper-V, WSL, VirtualBox adapter / Windows ตั้ง network เป็น Public");
      Serial.println("[OTA-DBG]   ทดสอบ: คอมรัน python -m http.server 8000 แล้วพิมพ์ที่นี่ P<IP คอม>:8000");
      break;
    case OTA_RECEIVE_ERROR:
      Serial.println("[OTA-DBG] → รับข้อมูลขาดกลางทาง: สัญญาณอ่อน (RSSI ต่ำกว่า -75) หรือไฟตก ลองวางใกล้มือถือ/เสียบ USB");
      break;
    case OTA_END_ERROR:
      Serial.println("[OTA-DBG] → ไม่ได้รับครบ/ตรวจ MD5 ไม่ผ่าน (ถ้ามาหลัง code 2 = ผลต่อเนื่องจากต่อคอมไม่ได้)");
      break;
    default: break;
  }
  otaDbgStartMs = 0;
}

// คำสั่ง P<ip>:<port> — ให้บอร์ดลองต่อ TCP ไปหาคอม
static void otaDbgProbe(String arg) {
  arg.trim();
  int colon = arg.indexOf(':');
  String ipStr = colon > 0 ? arg.substring(0, colon) : arg;
  uint16_t port = colon > 0 ? (uint16_t)arg.substring(colon + 1).toInt() : 8000;
  IPAddress ip;
  if (!ip.fromString(ipStr) || port == 0) {
    Serial.println("[OTA-DBG] รูปแบบ: P10.210.82.5:8000  (IP ของคอมจาก ipconfig)");
    return;
  }
  Serial.printf("[OTA-DBG] ลองต่อ TCP ไป %s:%u ...\n", ip.toString().c_str(), port);
  WiFiClient c;
  uint32_t t0 = millis();
  if (c.connect(ip, port, 3000)) {
    Serial.printf("[OTA-DBG] ต่อได้ใน %lu ms ✓ บอร์ด→คอม ผ่าน (ถ้า OTA ยังล้ม ให้ลอง IDE ปิด-เปิด / espota -I)\n",
                  (unsigned long)(millis() - t0));
    c.stop();
  } else {
    Serial.printf("[OTA-DBG] ต่อไม่ได้ (%lu ms) ✗ คอมไม่รับการเชื่อมต่อขาเข้า หรือ hotspot กั้นเครื่องต่อเครื่อง\n",
                  (unsigned long)(millis() - t0));
  }
}

// ใช้ใน handler ที่อ่าน Serial ทีละตัวอักษร: คืน true ถ้าเป็นคำสั่ง OTA และจัดการแล้ว
static bool otaDbgSerialCommand(char c, const char *host) {
  if (c == 'o') { otaDbgPrintStatus(host); return true; }
  if (c == 'P') { otaDbgProbe(Serial.readStringUntil('\n')); return true; }
  return false;
}
