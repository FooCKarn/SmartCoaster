// gateway/firebase_auth.h — gateway ล็อกอิน Firebase Auth (email/password) ผ่าน REST (E5)
//
// 1) signInWithPassword → ได้ idToken (อายุ 1 ชม.) + refreshToken
// 2) ทุกคำขอไป RTDB แนบ ?auth=<idToken>  → rules ตรวจได้ว่าเป็น uid ของ gateway
// 3) ก่อน idToken หมดอายุ 5 นาที ขอใหม่ด้วย refreshToken (ไม่ต้องส่งรหัสผ่านซ้ำ)
// ใช้จาก netTask เท่านั้น
#pragma once
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <stdarg.h>
#include "secrets.h"
#include "root_ca.h"
#include "health.h"         // gwLog: error ขึ้น /logs ด้วย

#ifndef FB_API_KEY
#define FB_API_KEY  ""
#endif
#ifndef FB_EMAIL
#define FB_EMAIL    ""     // ว่าง = ไม่ล็อกอิน (ใช้ได้เฉพาะ rules แบบ test mode)
#endif
#ifndef FB_PASSWORD
#define FB_PASSWORD ""
#endif

// เปิดการล็อกอิน Firebase เฉพาะเมื่อกรอก FB_EMAIL ไว้
inline bool fbAuthEnabled() { return strlen(FB_EMAIL) > 0; }

struct FbAuth {
  String idToken, refreshToken, uid;
  uint32_t expiresAtMs = 0;
  uint32_t lastTryMs = 0;
  uint32_t backoffMs = 15000;   // #48: รอก่อนลองล็อกอินใหม่ (รอบนี้)
  uint32_t nextWaitMs = 15000;  // ถ้าพลาดอีก รอเท่านี้ เพิ่มทีละเท่า 15 วิ → 30 → 60 … สูงสุด 10 นาที
  uint32_t fails = 0;           // ล็อกอิน/ต่ออายุพลาดกี่ครั้งตั้งแต่บูต
} fbAuth;

const uint32_t AUTH_BACKOFF_MIN_MS   = 15000;
const uint32_t AUTH_BACKOFF_MAX_MS   = 10UL * 60 * 1000;
const uint32_t AUTH_QUOTA_WAIT_MS    = 10UL * 60 * 1000;   // Firebase บอกว่าขอถี่เกิน → รออย่างน้อย 10 นาที

// error ล่าสุดของการส่งขึ้น cloud (เก็บแบบ char[] เพราะ nodeTask อ่านไปใส่ใน readings ข้าม task)
char     gwLastErr[48] = "";
volatile uint32_t gwLastErrMs = 0;
void gwSetErr(const char *fmt, ...) {
  char tmp[sizeof(gwLastErr)] = {0};   // ศูนย์ทั้งก้อน → nodeTask อ่านระหว่างคัดลอกก็ยังมีตัวจบ string
  va_list ap; va_start(ap, fmt); vsnprintf(tmp, sizeof(tmp), fmt, ap); va_end(ap);
  memcpy(gwLastErr, tmp, sizeof(tmp));
  gwLastErrMs = millis();
  // 5 ธ.ค.: ส่งขึ้น /logs ด้วย แต่ข้อความเดิมซ้ำไม่เกิน 1 ครั้ง/10 นาที (RTDB พลาดได้ทุก 5 วิ ตอนเน็ตแย่)
  static char lastLogged[sizeof(gwLastErr)] = "";
  static uint32_t lastLoggedMs = 0;
  if (strcmp(tmp, lastLogged) != 0 || millis() - lastLoggedMs > 10UL * 60 * 1000) {
    memcpy(lastLogged, tmp, sizeof(tmp));
    lastLoggedMs = millis();
    gwLog('W', "cloud error: %s", tmp);
  }
}

inline bool authQuotaMsg(const char *msg) {
  return strstr(msg, "QUOTA_EXCEEDED") || strstr(msg, "TOO_MANY_ATTEMPTS");
}

void authFailed(int code, const char *msg) {
  fbAuth.fails++;
  bool quota = authQuotaMsg(msg);
  uint32_t wait = fbAuth.nextWaitMs;
  if (quota && wait < AUTH_QUOTA_WAIT_MS) wait = AUTH_QUOTA_WAIT_MS;
  fbAuth.backoffMs  = wait;                                 // รอบนี้รอเท่านี้ (นับจาก lastTryMs)
  fbAuth.nextWaitMs = min(wait * 2, AUTH_BACKOFF_MAX_MS);   // พลาดอีก → รอนานขึ้นเท่าตัว
  Serial.printf("[AUTH] พลาด %d %s → รอ %lu วิ ก่อนลองใหม่%s\n", code, msg, (unsigned long)(wait / 1000),
                quota ? " (Firebase บอกว่าขอถี่เกิน)" : "");
  gwSetErr("auth %d %s", code, msg);
}

// 7 ธ.ค. (#48 รอบ 2): ล็อกอินสำเร็จยังไม่รีเซ็ต backoff เพราะถ้า RTDB ตอบ 401 กับ token ใหม่
// (เช่น uid ไม่ตรงกับ database.rules.json) เดิมจะล็อกอินใหม่ทุก 15 วิ ไม่มีวันจบ → QUOTA_EXCEEDED
// รีเซ็ตตอน RTDB ตอบ 200 แทน (fbAuthCloudOk ใน cloud.h)
void authOk() {
  fbAuth.backoffMs = AUTH_BACKOFF_MIN_MS;   // รอบนี้สำเร็จแล้ว แต่ nextWaitMs ยังเพิ่มต่อถ้าโดน 401 อีก
}

// RTDB ตอบ 200 → token ใช้ได้จริง รีเซ็ตเวลารอ (backoff) กลับเป็นค่าต่ำสุด
inline void fbAuthCloudOk() {
  fbAuth.backoffMs = fbAuth.nextWaitMs = AUTH_BACKOFF_MIN_MS;
}

void secureClient(WiFiClientSecure &c) {
  c.setHandshakeTimeout(15);   // 5 ธ.ค.: TLS handshake ค้างได้ไม่เกิน 15 วิ (ค่าเดิม 120 วิ ทำ netTask นิ่งนาน)
#ifdef SC_ROOT_CA
  c.setCACert(SC_ROOT_CA);
#else
  c.setInsecure();
#endif
}

// POST แล้วอ่าน JSON ตอบกลับ คืน HTTP code
int authPost(const String &url, const char *contentType, const String &body, JsonDocument &out) {
  WiFiClientSecure client;
  secureClient(client);
  HTTPClient http;
  http.setConnectTimeout(8000);
  http.setTimeout(8000);
  if (!http.begin(client, url)) return -2;
  http.addHeader("Content-Type", contentType);
  int code = http.POST(body);
  if (code > 0) deserializeJson(out, http.getString());
  http.end();
  return code;
}

bool fbSignIn() {
  JsonDocument req, res;
  req["email"] = FB_EMAIL;
  req["password"] = FB_PASSWORD;
  req["returnSecureToken"] = true;
  String body; serializeJson(req, body);
  int code = authPost(String("https://identitytoolkit.googleapis.com/v1/accounts:signInWithPassword?key=") + FB_API_KEY,
                      "application/json", body, res);
  if (code != 200) {
    Serial.printf("[AUTH] sign-in FAILED %d %s\n", code, (const char *)(res["error"]["message"] | ""));
    authFailed(code, res["error"]["message"] | "");
    return false;
  }
  fbAuth.idToken      = res["idToken"].as<String>();
  fbAuth.refreshToken = res["refreshToken"].as<String>();
  fbAuth.uid          = res["localId"].as<String>();
  fbAuth.expiresAtMs  = millis() + (uint32_t)(res["expiresIn"].as<String>().toInt()) * 1000UL;
  Serial.printf("[AUTH] signed in  uid=%s  <- ใส่ uid นี้ใน firebase/database.rules.json\n", fbAuth.uid.c_str());
  return true;
}

bool fbRefresh(bool &quota) {
  quota = false;
  JsonDocument res;
  int code = authPost(String("https://securetoken.googleapis.com/v1/token?key=") + FB_API_KEY,
                      "application/x-www-form-urlencoded",
                      "grant_type=refresh_token&refresh_token=" + fbAuth.refreshToken, res);
  if (code != 200) {
    Serial.printf("[AUTH] refresh FAILED %d %s\n", code, (const char *)(res["error"]["message"] | ""));
    const char *m = res["error"]["message"] | "";
    if (authQuotaMsg(m)) {        // #48: โดน quota ตอนต่ออายุ → ไม่ต้องลองรหัสผ่านต่อทันที รอ 10 นาที
      quota = true;
      authFailed(code, m);
      return false;
    }
    // refresh token เสีย/หมดอายุ → ทิ้งไป รอบหน้าใช้รหัสผ่าน (ตามเวลารอ backoff)
    if (strstr(m, "TOKEN_EXPIRED") || strstr(m, "INVALID_REFRESH_TOKEN") || strstr(m, "USER_")) fbAuth.refreshToken = "";
    return false;
  }
  fbAuth.idToken      = res["id_token"].as<String>();
  fbAuth.refreshToken = res["refresh_token"].as<String>();
  fbAuth.expiresAtMs  = millis() + (uint32_t)(res["expires_in"].as<String>().toInt()) * 1000UL;
  Serial.println("[AUTH] token refreshed");
  return true;
}

// token ยังใช้ได้อีก > 5 นาที (ไม่ต้องต่อ identitytoolkit/securetoken)
inline bool fbTokenFresh() {
  return fbAuth.idToken.length() && (int32_t)(fbAuth.expiresAtMs - millis()) > 5 * 60 * 1000;
}

// คืน token ที่ยังใช้ได้ ("" = ยังไม่มี) เรียกก่อนทุกคำขอ
String fbToken() {
  if (!fbAuthEnabled()) return "";
  if (fbTokenFresh()) return fbAuth.idToken;
  // #48: เพิ่งลองไป รอก่อน (backoff) ไม่งั้นยิง identitytoolkit รัวจนโดน QUOTA_EXCEEDED
  if (fbAuth.lastTryMs && millis() - fbAuth.lastTryMs < fbAuth.backoffMs) return fbAuth.idToken;
  fbAuth.lastTryMs = millis();
  bool quota = false;
  bool ok = fbAuth.refreshToken.length() ? fbRefresh(quota) : false;
  if (!ok && !quota) ok = fbSignIn();   // พลาดแล้ว fbSignIn/fbRefresh เรียก authFailed() ตั้งเวลารอให้แล้ว
  if (ok) authOk();
  return ok ? fbAuth.idToken : "";
}

// RTDB ตอบ 401 → token เสีย ล้างแล้วล็อกอินใหม่รอบหน้า
// #48: ไม่ล้าง lastTryMs แล้ว (เดิมล้าง = ล็อกอินใหม่ทันทีทุกครั้งที่โดน 401 → ยิงรัวจนโดน QUOTA_EXCEEDED)
// 7 ธ.ค.: 401 นับเป็นการพลาดด้วย → รอบหน้ารอนานขึ้นเท่าตัว (นับจากการล็อกอินครั้งล่าสุด)
//   token เก่าที่ใช้มานานแล้วโดน 401 → lastTryMs นานแล้ว ล็อกอินใหม่ได้ทันที
//   token ใหม่โดน 401 ซ้ำ ๆ (rules/uid ผิด) → รอ 15 → 30 → 60 วิ … สูงสุด 10 นาที ไม่ยิงรัว
void fbTokenRejected() {
  fbAuth.idToken = "";
  fbAuth.refreshToken = "";
  fbAuth.fails++;
  fbAuth.backoffMs  = fbAuth.nextWaitMs;
  fbAuth.nextWaitMs = min(fbAuth.nextWaitMs * 2, AUTH_BACKOFF_MAX_MS);
  Serial.printf("[AUTH] RTDB ตอบ 401 (token ถูกปฏิเสธ เช็ค uid ใน database.rules.json) → รอ %lu วิ ก่อนล็อกอินใหม่\n",
                (unsigned long)(fbAuth.backoffMs / 1000));
  gwSetErr("rtdb 401 token rejected");
}
