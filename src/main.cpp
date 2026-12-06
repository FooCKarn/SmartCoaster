// ไฟล์รวมสำหรับ PlatformIO: เลือก sketch ที่จะคอมไพล์จาก flag SC_SKETCH_* ที่ตั้งใน platformio.ini
// แต่ละ environment จะ include ไลบรารีที่ sketch นั้นใช้ แล้ว include ไฟล์ .ino ตัวจริง (Arduino IDE ใช้ไฟล์ .ino ตรงๆ ได้เลย)
#include <Arduino.h>

#if defined(SC_SKETCH_NODE)
// firmware node (แผ่นรองแก้ว)
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <HX711.h>
#include "../node/node.ino"
#elif defined(SC_SKETCH_GATEWAY)
// firmware gateway (กล่องป้าย)
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <DHT.h>
#include <LittleFS.h>
#include <time.h>
#include "../gateway/gateway.ino"
#elif defined(SC_SKETCH_T01_BLINK)
// ทดสอบ LED กะพริบ + พิมพ์ MAC
#include <WiFi.h>
#include <esp_wifi.h>
#include "../tests/t01_blink/t01_blink.ino"
#elif defined(SC_SKETCH_T02_DHT11)
// ทดสอบ DHT11
#include <DHT.h>
#include "../tests/t02_dht11/t02_dht11.ino"
#elif defined(SC_SKETCH_T03_PIR)
// ทดสอบ PIR
#include "../tests/t03_pir/t03_pir.ino"
#elif defined(SC_SKETCH_T04_SOUND)
// ทดสอบเซนเซอร์เสียง
#include "../tests/t04_sound/t04_sound.ino"
#elif defined(SC_SKETCH_T05_SERVO)
// ทดสอบเซอร์โว + ปุ่มหยุด
#include "../tests/t05_servo/t05_servo.ino"
#elif defined(SC_SKETCH_T06_ULTRASONIC)
// ทดสอบ HC-SR04
#include "../tests/t06_ultrasonic/t06_ultrasonic.ino"
#elif defined(SC_SKETCH_T07_HX711_CAL)
// หา CAL_FACTOR ของ load cell
#include <HX711.h>
#include "../tests/t07_hx711_cal/t07_hx711_cal.ino"
#elif defined(SC_SKETCH_T08_HX711_WEIGH)
// ทดสอบชั่งน้ำหนักจริง
#include <HX711.h>
#include "../tests/t08_hx711_weigh/t08_hx711_weigh.ino"
#elif defined(SC_SKETCH_T10_LINE)
// ทดสอบส่ง LINE
#include "../tests/t10_line/t10_line.ino"
#elif defined(SC_SKETCH_T12_TLS)
// ทดสอบตรวจ certificate (TLS)
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include "../tests/t12_tls/t12_tls.ino"
#elif defined(SC_SKETCH_T15_POWER_CHECK)
// ทดสอบระบบไฟ / พลังงาน
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <Preferences.h>
#include <Wire.h>
#include "../tests/t15_power_check/t15_power_check.ino"
#else
// ไม่ได้เลือก environment → หยุดคอมไพล์พร้อมบอกวิธีแก้
#error "Select a sketch using a PlatformIO environment in platformio.ini"
#endif
