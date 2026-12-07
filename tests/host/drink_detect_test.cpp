// ทดสอบ gateway/drink_detect.h บนคอม:  g++ -std=c++17 tests/host/drink_detect_test.cpp -o /tmp/dd && /tmp/dd
#include <cstdio>
#include <vector>
#include "../../gateway/drink_detect.h"

static int fails = 0;
struct Out { int drinks = 0, refills = 0, undo = 0; float ml = 0; };
static Out run(const std::vector<float> &w) {
  DrinkDetector d; Out o; float a;
  for (float x : w) {
    DrinkEvent e = d.update(x, &a);
    if (e == EV_DRINK) { o.drinks++; o.ml += a; }
    if (e == EV_REFILL) o.refills++;
    if (e == EV_REFILL_UNDO) o.undo++;
  }
  return o;
}
static std::vector<float> rep(float v, int n) { return std::vector<float>(n, v); }
static std::vector<float> cat(std::initializer_list<std::vector<float>> l) {
  std::vector<float> r; for (auto &v : l) r.insert(r.end(), v.begin(), v.end()); return r;
}
#define CHECK(c, msg) do { if (!(c)) { printf("FAIL: %s\n", msg); fails++; } else printf("ok:   %s\n", msg); } while (0)

int main() {
  // ข้อมูลจริง 6 ธ.ค. 02:12: 405.8 → ของวางทับ 574 → เอาออก 405.9 (ไม่มีการยกแก้ว)
  Out a = run(cat({rep(405.8f, 5), rep(574, 5), rep(405.9f, 5)}));
  CHECK(a.drinks == 0 && a.undo == 1 && a.refills == 1, "ของวางทับแล้วเอาออก ไม่นับดื่ม");
  // ดื่มปกติ
  Out b = run(cat({rep(300, 5), rep(2, 2), rep(250, 5)}));
  CHECK(b.drinks == 1 && b.ml > 45 && b.ml < 55, "ยกแก้วดื่ม 50 ml นับ 1 ครั้ง");
  // เติมน้ำจริงแล้วดื่มทีหลัง (ยกแก้ว) ยังนับ
  Out c = run(cat({rep(100, 5), rep(300, 5), rep(2, 2), rep(100, 5)}));
  CHECK(c.drinks == 1 && c.undo == 0, "เติมแล้วยกแก้วดื่มกลับเท่าเดิม ยังนับว่าดื่ม");
  // เติมน้ำแล้วผ่านไปนาน (> 3 นาที) ค่อยลดเท่าเดิมโดยไม่เห็นยก → นับดื่ม (ไม่ใช่ของวางทับ)
  Out e = run(cat({rep(100, 5), rep(300, 60), rep(100, 5)}));
  CHECK(e.drinks == 1 && e.undo == 0, "ลดลงหลังเติมนานแล้ว นับว่าดื่ม");
  // เติมแล้วลดไม่เท่าเดิม → ดื่มจริง
  Out f = run(cat({rep(100, 5), rep(300, 5), rep(220, 5)}));
  CHECK(f.drinks == 1 && f.undo == 0, "เติมแล้วดื่มไปบางส่วน นับว่าดื่ม");
  printf(fails ? "\n%d FAILED\n" : "\nall passed\n", fails);
  return fails != 0;
}
