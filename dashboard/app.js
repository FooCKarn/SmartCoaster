const $ = (id) => document.getElementById(id);
const currentPage = document.body.dataset.page; // "dashboard" หรือ "sensors"
const GOAL_ML = 2000;
const PRESENCE_CM = 80;
const SOUND_MAX_P2P = 500; // Scale reference สำหรับคำนวณ % เสียงของ KY-038
const SOUND_QUIET_P2P = 100; // < 100 p2p = ห้องเงียบ
const SOUND_LOUD_P2P = 300;  // > 300 p2p = high sound for dashboard display

// ระดับเสียงจาก sound_p2p — ใช้ร่วมกันทั้งหน้า Sensors และหน้า Hydration ให้ตรงกัน
function soundLevel(p2p) {
  const v = typeof p2p === "number" && !Number.isNaN(p2p) ? p2p : 0;
  if (v > SOUND_LOUD_P2P) return "loud";
  if (v < SOUND_QUIET_P2P) return "quiet";
  return "normal";
}
const OFFLINE_TIMEOUT_MS = 30 * 1000; // เกิน 30 วินาทีโดยไม่มีข้อมูลใหม่ = Offline

let lastTelemetryTs = null;
let lastSensorPayload = null;
let isMockMode = false;
let currentNodeId = "coaster-01";
let isDemoSpeed = false;
let currentIsSim = false;
let isTestMode = false;     // เปิดด้วย ?test: ข้อมูลปลอม 3 node ไม่ต่อ Firebase   // node ที่เลือกอยู่เป็น node จำลอง (latest.sim)
// เวลาเครื่องคอมไม่ตรงกับเวลาจริง (ช้า/เร็วไปหลายสิบวิ) จะทำให้ขึ้น Offline ผิด ๆ
// Firebase บอกได้ว่านาฬิกาเครื่องนี้ต่างจากเซิร์ฟเวอร์เท่าไร → ใช้ serverNow() แทน Date.now()
let serverTimeOffsetMs = 0;
const serverNow = () => Date.now() + serverTimeOffsetMs;


// แปลงช่วงเวลา (ms) เป็นข้อความสั้น เช่น 45s, 12m, 2h 5m
function formatElapsed(ms) {
  const sec = Math.max(1, Math.floor(ms / 1000));
  if (sec < 60) return `${sec}s`;
  const min = Math.floor(sec / 60);
  if (min < 60) return `${min}m`;
  const hr = Math.floor(min / 60);
  return `${hr}h ${min % 60}m`;
}

// Helper อัปเดตป้าย Online / Offline ของเซนเซอร์แต่ละตัวบนหน้า Sensors
function setSensorBadge(badgeId, cardId, isOnline) {
  const badge = $(badgeId);
  if (badge) {
    badge.className = `sensor-badge ${isOnline ? "is-online" : "is-offline"}`;
    const label = badge.querySelector("span");
    if (label) label.textContent = isOnline ? "Online" : "Offline";
  }
  if (cardId) {
    const card = $(cardId);
    if (card) {
      card.classList.remove("accent-green", "accent-red", "accent-yellow", "accent-blue");
      card.classList.add(isOnline ? "accent-green" : "accent-red");
    }
  }
}

// อัปเดตป้ายสถานะของเซนเซอร์แต่ละตัว (เฉพาะหน้า Sensors)
function updatePerSensorStatuses(v, deviceOnline) {
  if (currentPage !== "sensors") return;

  // อุปกรณ์ออฟไลน์หรือยังไม่มีข้อมูล → ทุกเซนเซอร์ขึ้น Offline
  if (!deviceOnline || !v) {
    setSensorBadge("st-hx711", null, false);
    setSensorBadge("st-hcsr04", "card-hcsr04", false);
    setSensorBadge("st-temp", "card-temp", false);
    setSensorBadge("st-rh", "card-rh", false);
    setSensorBadge("st-sound", "card-sound", false);
    setSensorBadge("st-rssi", "card-rssi", false);
    setSensorBadge("st-pir", "card-pir", false);
    return;
  }

  // เช็กว่าแต่ละเซนเซอร์ส่งค่าที่ใช้ได้มาหรือไม่
  const hx711Ok = Number.isFinite(v.weight_g);
  const hcsr04Ok = Number.isFinite(v.dist_cm);
  const tempOk = Number.isFinite(v.room_t) && v.room_t > 0;
  const rhOk = Number.isFinite(v.room_rh) && v.room_rh > 0;
  const soundOk = Number.isFinite(v.sound_p2p) && v.sound_p2p >= 0;
  const rssiOk = Number.isFinite(v.rssi) && v.rssi !== 0;
  const pirOk = Number.isFinite(v.motion_count);

  // ตั้งป้ายของแต่ละการ์ดตามผลเช็ก
  setSensorBadge("st-hx711", null, hx711Ok);
  setSensorBadge("st-hcsr04", "card-hcsr04", hcsr04Ok);
  setSensorBadge("st-temp", "card-temp", tempOk);
  setSensorBadge("st-rh", "card-rh", rhOk);
  setSensorBadge("st-sound", "card-sound", soundOk);
  setSensorBadge("st-rssi", "card-rssi", rssiOk);
  setSensorBadge("st-pir", "card-pir", pirOk);
}

// อัปเดตป้าย Online/Offline ของอุปกรณ์จากเวลาที่ได้ข้อมูลล่าสุด (เรียกทุก 2 วินาที)
function updateDeviceOnlineStatus() {
  const badge = $("deviceStatusBadge");
  const stateText = $("deviceState");
  const connDot = $("connDot");
  const statusEl = $("status");
  const lastUpdateEl = $("lastUpdate");

  // โหมดจำลอง: ขึ้นป้าย Mock และถือว่าเซนเซอร์ทำงานทุกตัว
  if (isMockMode) {
    if (badge) badge.className = "device-status is-mock";
    if (stateText) stateText.textContent = "Mock";
    if (connDot) connDot.className = "pulse-dot";
    updatePerSensorStatuses(lastSensorPayload, true);
    return;
  }

  // ยังไม่เคยได้ข้อมูลเลย → Offline
  if (!lastTelemetryTs) {
    if (badge) badge.className = "device-status is-offline";
    if (stateText) stateText.textContent = "Offline";
    if (connDot) connDot.className = "pulse-dot offline";
    updatePerSensorStatuses(null, false);
    return;
  }

  // ออนไลน์ถ้าข้อมูลล่าสุดใหม่กว่า OFFLINE_TIMEOUT_MS (ใช้เวลาฝั่ง server)
  const ageMs = serverNow() - lastTelemetryTs;
  const isOnline = ageMs <= OFFLINE_TIMEOUT_MS;

  // ออนไลน์: แสดงแหล่งข้อมูล, node ที่ดูอยู่ และเวลาอัปเดต
  if (isOnline) {
    if (badge) badge.className = "device-status is-online";
    if (stateText) stateText.textContent = "Online";
    if (connDot) connDot.className = "pulse-dot online";
    if (statusEl) {
      statusEl.textContent = `${isTestMode ? "TEST DATA (fake, no Firebase)" : "LIVE FIREBASE" + (isDemoSpeed ? " (VIDEO MODE)" : "")} | NODE ${currentNodeId}${currentIsSim ? " (SIM)" : ""}`;
    }
    if (lastUpdateEl) {
      lastUpdateEl.textContent = "UPDATED: " + new Date(lastTelemetryTs).toLocaleTimeString("en-GB");
    }
  // ออฟไลน์: แสดงว่าเงียบไปนานเท่าไร
  } else {
    const ago = formatElapsed(ageMs);
    if (badge) badge.className = "device-status is-offline";
    if (stateText) stateText.textContent = "Offline";
    if (connDot) connDot.className = "pulse-dot offline";
    if (statusEl) {
      statusEl.textContent = `DEVICE OFFLINE (${ago} ago) | NODE ${currentNodeId}${currentIsSim ? " (SIM)" : ""}`;
    }
    if (lastUpdateEl) {
      lastUpdateEl.textContent = `LAST SEEN: ${new Date(lastTelemetryTs).toLocaleTimeString("en-GB")} (${ago} ago)`;
    }
  }

  // อัปเดตป้ายของเซนเซอร์ตามสถานะอุปกรณ์
  updatePerSensorStatuses(lastSensorPayload, isOnline);
}

// ตรวจสถานะ Online/Offline ซ้ำทุก 2 วินาที
setInterval(updateDeviceOnlineStatus, 2000);

// สร้างข้อมูลน้ำหนักจำลองจากช่วงคงที่ [น้ำหนัก, จำนวนจุด] ห่างกันจุดละ 5 นาที
function mockWeightSeries(plateaus) {
  const pts = plateaus.flatMap(([w, n]) => Array(n).fill(w));
  const now = Date.now();
  return pts.map((w, i) => {
    const ts = now - (pts.length - 1 - i) * 5 * 60 * 1000;
    return { ts, time: new Date(ts).toLocaleTimeString("en-GB", { hour: "2-digit", minute: "2-digit" }), weight_g: w, temp: 30, rh: 67 };
  });
}

// ============================================================================
// 1. MOCK DATA (ข้อมูลจำลองสำหรับผู้ใช้คนเดียว: coaster-01)
// ============================================================================
const MOCK_DATA = {
  node_id: "coaster-01",
  seq: 1532,
  ts: Date.now(),
  weight_g: 312.4,
  dist_cm: 20,          // Ultrasonic < 80 cm contributes to presence
  present: true,
  batt_mv: 3910,        // ~68%
  rssi: -54,
  room_t: 30,
  room_rh: 67,
  sound_p2p: 120,       // > 300 = เสียงดัง/คุยอยู่ (สีเหลือง)
  motion_count: 14,
  daily_ml: 1350,
  hourly_rate: 168,
  week_ml: [1800, 2050, 1500, 1250, 1900, 2100, 1700],
  pkts_retried: 95,
  last_sip_ts: Date.now() - 15 * 60 * 1000,
  last_sip_ml: 45,
  ai_risk: "moderate",
  alert_state: "idle",
  hourly_labels: ["09:00", "10:00", "11:00", "12:00", "13:00", "14:00"],
  hourly_ml: [250, 200, 150, 300, 250, 200],
  sips: [
    { time: "14:20", ml: 45, note: "While coding" },
    { time: "13:45", ml: 155, note: "After lunch break" },
    { time: "12:30", ml: 300, note: "With lunch" },
    { time: "11:10", ml: 150, note: "SG90 flag reminder" },
  ],
  // จุดละ 5 นาที: น้ำหนักนิ่ง 3 จุดต่อช่วง แล้วลดลง = ดื่ม, เพิ่มขึ้น = เติมน้ำ (dashboard คำนวณ ml จากน้ำหนักที่หายไปเอง)
  history: mockWeightSeries([[480, 3], [435, 3], [390, 3], [345, 3], [560, 3], [515, 3]]),
};

// ============================================================================
// แถบเลื่อนใต้กราฟ: thumb กว้างตามสัดส่วนช่วงที่เห็น ลาก/กดที่ราง/ใช้ปุ่มลูกศร เพื่อเลื่อนดูช่วงเวลาอื่น
// ============================================================================
// chart       = กราฟ Chart.js (แกน x เป็นแบบ category คือเลขลำดับของข้อมูล)
// ids         = id ของ track / thumb / ข้อความช่วงเวลา
// defaultSpan = จำนวนจุดที่แสดงตอนเริ่มต้น (Infinity = แสดงทั้งหมด)
// limits      = object limits.x ของ plugin zoom (ถ้ามี) ใช้กันเลื่อนเลยขอบข้อมูล
// onChange    = เรียกทุกครั้งที่วาดแถบใหม่ ส่ง { full, atDefault } (full = เห็นข้อมูลทั้งหมดอยู่, atDefault = อยู่ที่มุมมองเริ่มต้น)
// wheelOnChart = true: ล้อเมาส์บนตัวกราฟเลื่อนช่วงเวลา / false: ปล่อยให้ plugin zoom ใช้ล้อซูมแทน (ล้อบนแถบเลื่อนยังเลื่อนได้)
function createChartScroller(chart, ids, { defaultSpan = Infinity, limits = null, onChange = null, wheelOnChart = true } = {}) {
  const track = $(ids.track);
  const thumb = $(ids.thumb);
  const rangeEl = $(ids.range);
  if (!chart || !track || !thumb) return null;

  // สถานะของแถบเลื่อน: จุดเริ่ม, จำนวนจุดที่แสดง และตามข้อมูลล่าสุดอัตโนมัติไหม
  const MIN_THUMB_PX = 28;
  const state = { min: 0, span: defaultSpan, followEnd: true };
  let total = 0;
  let drag = null;

  // ช่วงที่กราฟแสดงอยู่จริง (index ของจุดแรก, จำนวนจุด)
  function readView() {
    const x = chart.scales.x;
    if (!x || !total) return { min: 0, span: 0 };
    const min = Math.max(0, Math.round(x.min));
    const max = Math.min(total - 1, Math.round(x.max));
    return { min, span: Math.max(1, max - min + 1) };
  }

  // วาดแถบเลื่อนใหม่: ขนาด/ตำแหน่งปุ่มตามช่วงที่แสดง และข้อความช่วงเวลา
  function render() {
    const { min, span } = readView();
    const full = !total || span >= total;
    const trackW = track.clientWidth;
    const thumbW = full ? trackW : Math.max(MIN_THUMB_PX, (trackW * span) / total);
    const free = trackW - thumbW;
    thumb.style.width = `${thumbW}px`;
    thumb.style.left = `${full ? 0 : (min / (total - span)) * free}px`;
    track.classList.toggle("is-full", full);
    track.setAttribute("aria-valuemin", "0");
    track.setAttribute("aria-valuemax", String(full ? 0 : total - span));
    track.setAttribute("aria-valuenow", String(min));
    if (rangeEl) {
      const labels = chart.data.labels;
      rangeEl.textContent = total ? `${labels[min]} – ${labels[min + span - 1]}` : "–";
    }
    if (onChange) onChange({ full, atDefault: full || (state.followEnd && Math.abs(span - Math.min(defaultSpan, total)) <= 1) });
  }

  // จำช่วงที่ผู้ใช้เลือก เพื่อคงไว้ตอนมีข้อมูลใหม่เข้ามา (ถ้าอยู่ท้ายสุดจะตามข้อมูลล่าสุดต่อไป)
  function remember() {
    const { min, span } = readView();
    state.min = min;
    state.span = span >= total ? Infinity : span;
    state.followEnd = min + span >= total;
  }

  // ตั้งช่วงแกน x ของกราฟ (แสดงทั้งหมดถ้าช่วงยาวกว่าข้อมูล)
  function apply(min, span) {
    const x = chart.options.scales.x;
    if (span >= total) {
      x.min = undefined;
      x.max = undefined;
    } else {
      x.min = min;
      x.max = min + span - 1;
    }
    chart.update("none");
  }

  // ย้ายไปช่วงใหม่โดยไม่ให้เลยขอบข้อมูล แล้วจำค่าและวาดแถบใหม่
  function setView(min, span) {
    span = Math.min(Math.max(1, span), total);
    min = Math.min(Math.max(0, min), total - span);
    apply(min, span);
    remember();
    render();
  }

  // เรียกทุกครั้งที่ข้อมูลในกราฟเปลี่ยน
  function refresh() {
    total = chart.data.labels.length;
    if (limits) {
      limits.min = 0;
      limits.max = Math.max(0, total - 1);
    }
    const span = Math.min(state.span, total);
    const min = state.followEnd ? total - span : Math.min(state.min, total - span);
    apply(min, span);
    render();
  }

  // plugin zoom ขยับกราฟเอง: อ่านค่ามาอัปเดตแถบ (ระหว่างลาก) / ดึงกลับให้อยู่ในขอบข้อมูล (ตอนปล่อย)
  function sync() { remember(); render(); }
  function settle() { const v = readView(); setView(v.min, v.span); }

  // กลับไปช่วงเริ่มต้นและตามข้อมูลล่าสุด
  function reset() {
    state.span = defaultSpan;
    state.followEnd = true;
    refresh();
  }

  track.addEventListener("pointerdown", (e) => {
    const { min, span } = readView();
    if (!total || span >= total) return;
    const free = track.clientWidth - thumb.offsetWidth;
    if (free <= 0) return;
    e.preventDefault();
    track.focus({ preventScroll: true });
    if (e.target === thumb) {
      drag = { startX: e.clientX, startMin: min, span, free };
      track.setPointerCapture(e.pointerId);
      track.classList.add("is-dragging");
    } else {
      // กดที่ราง: ย้ายแถบไปอยู่กึ่งกลางตำแหน่งที่กด
      const rect = track.getBoundingClientRect();
      const ratio = (e.clientX - rect.left - thumb.offsetWidth / 2) / free;
      setView(Math.round(ratio * (total - span)), span);
    }
  });
  track.addEventListener("pointermove", (e) => {
    if (!drag) return;
    const shift = Math.round(((e.clientX - drag.startX) / drag.free) * (total - drag.span));
    setView(drag.startMin + shift, drag.span);
  });
  const endDrag = () => { drag = null; track.classList.remove("is-dragging"); };
  track.addEventListener("pointerup", endDrag);
  track.addEventListener("pointercancel", endDrag);

  // เลื่อนด้วยคีย์บอร์ด: ลูกศร = 10% ของช่วง, PageUp/Down = ทั้งช่วง, Home/End = ต้น/ท้าย
  track.addEventListener("keydown", (e) => {
    const { min, span } = readView();
    if (!total || span >= total) return;
    const step = Math.max(1, Math.round(span * 0.1));
    const moves = { ArrowLeft: -step, ArrowRight: step, PageUp: -span, PageDown: span };
    if (e.key === "Home") setView(0, span);
    else if (e.key === "End") setView(total - span, span);
    else if (e.key in moves) setView(min + moves[e.key], span);
    else return;
    e.preventDefault();
  });

  // ชี้เมาส์ที่กราฟ (หรือแถบ) แล้วหมุนล้อ/ปัดแทร็กแพดซ้าย-ขวา เพื่อเลื่อนโดยไม่ต้องคลิก
  // ล้อหมุนลง/ปัดขวา = ไปทางข้อมูลใหม่ (ขวา) ล้อหมุนขึ้น/ปัดซ้าย = ย้อนไปข้อมูลเก่า (ซ้าย)
  // ถ้าชนขอบแล้ว (เลื่อนต่อไม่ได้) จะไม่ดักล้อ ปล่อยให้เลื่อนหน้าเว็บตามปกติ
  let wheelRest = 0;
  const WHEEL_UNIT = { 0: 1, 1: 33, 2: 400 }; // deltaMode: pixel / line / page
  const onWheel = (e) => {
    if (e.ctrlKey) return; // Ctrl + ล้อ = ซูมหน้าเว็บของเบราว์เซอร์
    const { min, span } = readView();
    if (!total || span >= total) return;
    const raw = Math.abs(e.deltaX) > Math.abs(e.deltaY) ? e.deltaX : e.deltaY;
    const delta = raw * (WHEEL_UNIT[e.deltaMode] ?? 1);
    if (!delta) return;
    if ((delta < 0 && min <= 0) || (delta > 0 && min + span >= total)) {
      wheelRest = 0;
      return;
    }
    e.preventDefault();
    wheelRest += delta * span * 0.001; // ล้อ 1 คลิก (100) = เลื่อน 10% ของช่วงที่เห็น
    const step = Math.trunc(wheelRest);
    if (!step) return;
    wheelRest -= step;
    setView(min + step, span);
  };
  if (wheelOnChart) chart.canvas.addEventListener("wheel", onWheel, { passive: false });
  track.addEventListener("wheel", onWheel, { passive: false });

  // วาดใหม่เมื่อขนาดแถบเปลี่ยน
  if (typeof ResizeObserver !== "undefined") new ResizeObserver(render).observe(track);

  // ฟังก์ชันที่ให้ภายนอกเรียกใช้
  return { refresh, reset, sync, settle };
}

// ============================================================================
// 2. CHART INITIALIZATION
// ============================================================================
const hasChart = typeof Chart !== "undefined";
let chartW = null;
let chartRoom = null;
let weightScroller = null;
let roomScroller = null;
const ROOM_DEFAULT_POINTS = 30; // กราฟห้องเริ่มต้นแสดง 30 ค่าล่าสุด แล้วเลื่อนย้อนดูได้
const WEIGHT_DEFAULT_POINTS = 60; // กราฟน้ำหนักเริ่มต้นแสดง 60 ค่าล่าสุด แล้วเลื่อนย้อนดูได้ (ซูมได้ด้วยล้อเมาส์/ลากคลุม)
const weightLimitsX = { min: 0, max: 0 }; // แก้ค่าตามจำนวนข้อมูลใน scroller.refresh()

// หน้า Sensors: เปิด plugin zoom ของ Chart.js แล้วสร้างกราฟ
if (currentPage === "sensors" && hasChart) {
  if (window.ChartZoom) {
    Chart.register(window.ChartZoom);
  }

  if ($("chartW")) {
    chartW = new Chart($("chartW"), {
      type: "line",
      data: {
        labels: [],
        datasets: [
          {
            label: "Coaster weight (g)",
            data: [],
            borderColor: "#0284c7",
            backgroundColor: "rgba(2, 132, 199, 0.12)",
            fill: true,
            tension: 0.25,
          },
        ],
      },
      options: {
        responsive: true,
        maintainAspectRatio: false,
        animation: false,
        interaction: {
          mode: "index",
          intersect: false,
        },
        plugins: {
          legend: { display: false },
          tooltip: {
            callbacks: { label: (ctx) => `${ctx.dataset.label}: ${Math.round(ctx.parsed.y)}` },
          },
          zoom: {
            pan: {
              enabled: true,
              mode: "x",
              modifierKey: "shift",
              onPan: () => { if (weightScroller) weightScroller.sync(); },
              onPanComplete: () => { if (weightScroller) weightScroller.settle(); },
            },
            zoom: {
              wheel: {
                enabled: true,
                speed: 0.1,
              },
              pinch: {
                enabled: true,
              },
              drag: {
                enabled: true,
                backgroundColor: "rgba(26, 141, 174, 0.16)",
                borderColor: "#1a8dae",
                borderWidth: 1,
                threshold: 8,
              },
              mode: "x",
              onZoom: () => { if (weightScroller) weightScroller.sync(); },
              onZoomComplete: () => { if (weightScroller) weightScroller.settle(); },
            },
            limits: {
              x: weightLimitsX,
            },
          },
        },
        scales: {
          x: {
            ticks: { maxRotation: 0, autoSkip: true, maxTicksLimit: 10 },
          },
          y: {
            grid: { color: "#f1f5f9" },
            ticks: { precision: 0 }, // แกนน้ำหนักเป็นจำนวนเต็ม (g)
          },
        },
      },
    });

    // Double-click chart to reset zoom
    $("chartW").addEventListener("dblclick", () => {
      if (weightScroller) weightScroller.reset();
    });
  }

  // กราฟอุณหภูมิ / ความชื้นห้อง
  if ($("chartRoom")) {
    chartRoom = new Chart($("chartRoom"), {
      type: "line",
      data: {
        labels: [],
        datasets: [
          {
            label: "Temperature (°C)",
            data: [],
            borderColor: "#facc15",
            backgroundColor: "rgba(250, 204, 21, 0.15)",
            tension: 0.25,
            yAxisID: "yT",
          },
          {
            label: "Humidity (%)",
            data: [],
            borderColor: "#0284c7",
            backgroundColor: "rgba(2, 132, 199, 0.1)",
            tension: 0.25,
            yAxisID: "yH",
          },
        ],
      },
      options: {
        responsive: true,
        maintainAspectRatio: false,
        animation: false,
        scales: {
          x: { ticks: { maxRotation: 0, autoSkip: true, maxTicksLimit: 8 } },
          // แยกแกน: อุณหภูมิ (°C) ซ้าย, ความชื้น (%) ขวา แต่ละแกนมีช่วงของตัวเอง
          yT: {
            position: "left",
            grace: 1,
            title: { display: true, text: "°C", color: "#ca8a04" },
            ticks: { color: "#ca8a04", callback: (v) => `${v}°C` },
            grid: { color: "#f1f5f9" },
          },
          yH: {
            position: "right",
            grace: 3,
            title: { display: true, text: "%RH", color: "#0284c7" },
            ticks: { color: "#0284c7", callback: (v) => `${v}%` },
            grid: { drawOnChartArea: false },
          },
        },
      },
    });
  }

  weightScroller = createChartScroller(
    chartW,
    { track: "weightScrollTrack", thumb: "weightScrollThumb", range: "weightScrollRange" },
    {
      defaultSpan: WEIGHT_DEFAULT_POINTS,
      limits: weightLimitsX,
      wheelOnChart: false, // ล้อบนกราฟน้ำหนัก = ซูม (เลื่อนด้วยแถบ หรือ Shift + ลาก)
      onChange: ({ atDefault }) => { if ($("resetWeightZoom")) $("resetWeightZoom").hidden = atDefault; },
    }
  );
  roomScroller = createChartScroller(
    chartRoom,
    { track: "roomScrollTrack", thumb: "roomScrollThumb", range: "roomScrollRange" },
    { defaultSpan: ROOM_DEFAULT_POINTS }
  );
}

// ปุ่มรีเซ็ตการซูมกราฟน้ำหนัก
if (currentPage === "sensors" && $("resetWeightZoom")) {
  $("resetWeightZoom").addEventListener("click", () => {
    if (weightScroller) weightScroller.reset();
  });
}

// ตั้งสีไอคอนและจุดสถานะของแถว (green / yellow / red)
function setStatusRow(iconBoxId, dotId, level) {
  const box = $(iconBoxId);
  const dot = $(dotId);
  if (box) box.className = `ai-circle bg-${level}`;
  if (dot) dot.className = `status-dot dot-${level}`;
}

// ============================================================================
// 3. UI RENDER FUNCTIONS
// ============================================================================
// เขียน innerHTML เฉพาะเมื่อเนื้อหาเปลี่ยนจริง (ไม่งั้น DOM ถูกสร้างใหม่ทุกครั้งที่มีข้อมูลเข้า → หน้าเว็บกระพริบ)
function setHtmlIfChanged(el, html) {
  if (!el || el._lastHtml === html) return false;
  el._lastHtml = html;
  el.innerHTML = html;
  return true;
}

function renderWeekBars(mlList) {
  const el = $("weekBars");
  if (!el) return;
  if (!mlList.length) {
    setHtmlIfChanged(el, '<div class="hb-empty">No history yet</div>');
    return;
  }
  const n = mlList.length;
  const days = mlList.map((ml, i) => {
    const d = new Date();
    d.setDate(d.getDate() - (n - i));
    return {
      ml,
      short: d.toLocaleDateString("en-GB", { weekday: "short" }),
      full: d.toLocaleDateString("en-GB", { weekday: "short", day: "numeric", month: "short" }),
    };
  });
  const top = Math.ceil((Math.max(GOAL_ML, ...mlList) * 1.1) / 500) * 500;
  const ticks = [];
  for (let t = 0; t <= GOAL_ML; t += 1000) ticks.push(t);
  const pos = (ml) => (ml / top) * 100;

  // วาดกราฟแท่งยอดดื่ม 7 วัน: แกน y, เส้นเป้าหมาย, แท่งของแต่ละวัน และ tooltip
  // แอนิเมชันแท่งโตขึ้นเล่นแค่ครั้งแรก ครั้งต่อไปไม่เล่นซ้ำ (ไม่ให้แท่งยุบแล้วโตใหม่ทุกครั้งที่อัปเดต)
  if (el._lastHtml && el.querySelector(".hb-col")) el.classList.add("hb-static");
  setHtmlIfChanged(el, `
    <div class="hb-y">${ticks.map((t) => `<span style="bottom:${pos(t)}%">${t.toLocaleString()}</span>`).join("")}</div>
    <div class="hb-main">
      <div class="hb-plot">
        ${ticks.map((t) => `<div class="hb-line" style="bottom:${pos(t)}%"></div>`).join("")}
        <div class="hb-goal" style="bottom:${pos(GOAL_ML)}%"></div>
        ${days.map((d) => `
          <div class="hb-col" tabindex="0" style="--h:${pos(d.ml)}%" aria-label="${d.full}: ${d.ml} ml">
            <div class="hb-track"><div class="hb-bar${d.ml >= GOAL_ML ? " met" : ""}"></div></div>
            <div class="hb-tip" role="tooltip"><b class="mono">${d.full}</b><span class="mono">${d.ml.toLocaleString()} ml · ${Math.round((d.ml / GOAL_ML) * 100)}% of goal</span></div>
          </div>`).join("")}
      </div>
      <div class="hb-xs">${days.map((d) => `<span>${d.short}</span>`).join("")}</div>
    </div>`);
}

// วาดหน้า Dashboard: ความคืบหน้าเทียบเป้า, น้ำหนักแก้ว, การดื่มล่าสุด, สถานะ AI / โต๊ะ / ป้ายเตือน
function renderDashboardPage(v) {
  const dailyMl = Number.isFinite(v.daily_ml) ? v.daily_ml : 0;
  const pct = Math.min(100, Math.round((dailyMl / GOAL_ML) * 1000) / 10);
  const remain = Math.max(0, GOAL_ML - dailyMl);

  // วงกลมระดับน้ำและข้อความความคืบหน้า
  $("pctText").textContent = `${pct}%`;
  $("mlText").textContent = `${dailyMl.toLocaleString()} / ${GOAL_ML.toLocaleString()} ml`;
  $("remainText").textContent = remain > 0
    ? `${remain.toLocaleString()} ml remaining to reach your goal`
    : "Daily goal reached!";
  $("waterLevel").style.height = `${pct}%`;
  $("hourlyRateBadge").textContent = Number.isFinite(v.hourly_rate) ? `${v.hourly_rate} ml/hr` : "– ml/hr";
  $("currentWeight").textContent = Number.isFinite(v.weight_g) ? `${v.weight_g.toFixed(1)} g` : "– g";

  // เวลาและปริมาณของการดื่มครั้งล่าสุด
  $("lastSipTime").textContent = v.last_sip_ts
    ? new Date(v.last_sip_ts).toLocaleTimeString("en-GB", { hour: "2-digit", minute: "2-digit" })
    : "–";
  $("lastSipMl").textContent = Number.isFinite(v.last_sip_ml) ? `+${v.last_sip_ml} ml` : "–";

  // แสดงความเสี่ยงจาก AI เท่านั้น ไม่อนุมานจากยอดดื่มรายวัน
  const risk = v.ai_risk;
  if (risk === "normal") {
    setStatusRow("aiIconBox", "aiDot", "green");
    $("aiScore").textContent = "NORMAL";
    $("aiStatusText").textContent = "Low predicted hydration risk";
  } else if (risk === "moderate") {
    setStatusRow("aiIconBox", "aiDot", "yellow");
    $("aiScore").textContent = "MODERATE";
    $("aiStatusText").textContent = "Moderate predicted hydration risk";
  } else if (risk === "high") {
    setStatusRow("aiIconBox", "aiDot", "red");
    $("aiScore").textContent = "HIGH RISK";
    $("aiStatusText").textContent = "High predicted hydration risk";
  } else {
    setStatusRow("aiIconBox", "aiDot", "yellow");
    $("aiScore").textContent = "UNAVAILABLE";
    $("aiStatusText").textContent = "AI risk data unavailable";
  }
  if (Number.isFinite(v.ai_p)) $("aiScore").textContent += ` (${Math.round(v.ai_p * 100)}%)`;
  $("aiSubText").textContent = Number.isFinite(v.room_t) && Number.isFinite(v.room_rh)
    ? `Room temperature ${Math.round(v.room_t)}°C · Humidity ${Math.round(v.room_rh)}%`
    : "Room environment data unavailable";

  // สถานะ presence จาก gateway (PIR หรือ ultrasonic); ใช้ระยะเป็น fallback สำหรับข้อมูลเก่า
  const distancePresent = Number.isFinite(v.dist_cm) && v.dist_cm >= 5 && v.dist_cm < PRESENCE_CM;
  const atDesk = typeof v.present === "boolean" ? v.present : distancePresent;
  const distanceText = Number.isFinite(v.dist_cm) && v.dist_cm >= 0
    ? `Distance ${Math.round(v.dist_cm)} cm`
    : "Ultrasonic unavailable";
  const soundAvailable = Number.isFinite(v.sound_p2p);
  const sndLevel = soundAvailable ? soundLevel(v.sound_p2p) : null;
  const sndP2pText = soundAvailable ? `${v.sound_p2p} p2p` : "sound data unavailable";
  if (!atDesk) {
    setStatusRow("deskIconBox", "deskDot", "red");
    $("deskStatusText").textContent = "No desk presence detected";
    $("deskSubText").textContent = "Gateway presence flag is clear (PIR / ultrasonic)";
  } else if (sndLevel === "loud") {
    setStatusRow("deskIconBox", "deskDot", "yellow");
    $("deskStatusText").textContent = "Desk presence · High sound level";
    $("deskSubText").textContent = `${distanceText} · Sound is an AI input (${sndP2pText}); alerts are not paused`;
  } else if (sndLevel === null) {
    setStatusRow("deskIconBox", "deskDot", "yellow");
    $("deskStatusText").textContent = "Desk presence detected";
    $("deskSubText").textContent = `${distanceText} · ${sndP2pText}`;
  } else {
    setStatusRow("deskIconBox", "deskDot", "green");
    $("deskStatusText").textContent = "Desk presence detected";
    $("deskSubText").textContent = sndLevel === "quiet"
      ? `${distanceText} · Quiet sound level (${sndP2pText})`
      : `${distanceText} · Normal sound level (${sndP2pText})`;
  }

  // สถานะป้ายเตือน: กดหยุดฉุกเฉิน / พร้อม / ยกป้าย / ส่ง LINE แล้ว
  const alertState = v.alert_state || (v.servo_up ? "servo_up" : "idle");
  if (alertState === "estop") {
    setStatusRow("alertIconBox", "alertDot", "red");
    $("alertStatusText").textContent = "Emergency stop pressed (sign disabled)";
    $("alertSubText").textContent = "SG90: Off | Type c in the gateway Serial Monitor to release";
  } else if (alertState === "idle") {
    setStatusRow("alertIconBox", "alertDot", "green");
    $("alertStatusText").textContent = "System ready (flag retracted)";
    $("alertSubText").textContent = "SG90: Retracted | LINE: Immediate on raise; repeat after 10 minutes if unheeded";
  } else if (alertState === "servo_up") {
    setStatusRow("alertIconBox", "alertDot", "yellow");
    $("alertStatusText").textContent = "Reminder flag raised (waiting for sip)";
    $("alertSubText").textContent = "SG90: Raised | LINE: Sent on raise; repeat after 10 minutes if unheeded";
  } else {
    setStatusRow("alertIconBox", "alertDot", "red");
    $("alertStatusText").textContent = "LINE alert sent (30m cooldown)";
    $("alertSubText").textContent = "SG90: Raised | LINE: Notification delivered";
  }

  // กราฟยอดดื่ม 7 วัน
  renderWeekBars(v.week_ml || []);

  // รายการการดื่ม / เติมน้ำ
  if ($("sipLogList") && v.sips) {
    setHtmlIfChanged($("sipLogList"), v.sips
      .map(
        (s) => `
      <li class="sip-item${s.type === "refill" ? " is-refill" : ""}">
        <div>
          <span class="sip-time mono">${s.time}</span>
          ${s.type === "refill" ? '<span class="sip-tag">Refill</span>' : ""}
          <span style="color:#64748b; margin-left:8px;">${s.note}</span>
        </div>
        <span class="sip-amount mono">+${s.ml} ml</span>
      </li>`
      )
      .join(""));
  }
}

// แถบสัดส่วนแพ็กเก็ตที่ส่งผ่านในครั้งแรก เทียบกับที่ต้องส่งซ้ำ
function renderLinkSplit(v) {
  if (!$("lnkRow")) return;
  const total = v.seq ?? 0;
  const retried = v.pkts_retried;
  if (!total || retried == null) {
    $("lnkTotal").textContent = "No data";
    return;
  }
  const ok = Math.max(0, total - retried);
  const okPct = Math.round((ok / total) * 1000) / 10;
  const rtPct = Math.round((retried / total) * 1000) / 10;
  $("lnkTotal").textContent = `${total.toLocaleString()} packets`;
  $("lnkOkPct").textContent = okPct;
  $("lnkRtPct").textContent = rtPct;
  $("lnkOkN").textContent = `${ok.toLocaleString()} packets`;
  $("lnkRtN").textContent = `${retried.toLocaleString()} packets`;
  $("lnkRow").style.setProperty("--am", `${Math.max(okPct, 1)}fr`);
  $("lnkRow").style.setProperty("--pm", `${Math.max(rtPct, 1)}fr`);
}

function renderWeightChart(rows) {
  if (!chartW) return;
  const now = Date.now();
  const today0 = startOfDay(now); // จำกัดข้อมูลสูงสุดเฉพาะภายในวันนี้ (00:00 - ปัจจุบัน)
  let todayRows = rows.filter((r) => (r.ts ?? now) >= today0);

  // ถ้าข้อมูลเกิน 400 จุด ให้สุ่มเลือกทุก step จุด (เก็บจุดสุดท้ายไว้) ให้กราฟไม่หน่วง
  if (todayRows.length > 400) {
    const step = Math.ceil(todayRows.length / 400);
    todayRows = todayRows.filter((_, idx) => idx % step === 0 || idx === todayRows.length - 1);
  }

  chartW.data.labels = todayRows.map((r) => r.time);
  // แสดงเป็นกรัมเต็มหน่วย: ความต่างไม่ถึง 1 g ไม่ต้องโชว์ละเอียด
  chartW.data.datasets[0].data = todayRows.map((r) => (Number.isFinite(r.weight_g) ? Math.round(r.weight_g) : r.weight_g));
  chartW.data.datasets[0].pointRadius = todayRows.length > 80 ? 0 : 3;
  if (weightScroller) weightScroller.refresh();
  else chartW.update("none");
}

// วาดหน้า Sensors: ค่าล่าสุดของทุกเซนเซอร์และกราฟย้อนหลัง
function renderSensorsPage(v, historyRows = []) {
  renderLinkSplit(v);
  $("w").textContent = Number.isFinite(v.weight_g) ? `${Math.round(v.weight_g)} g` : "– g";
  $("d").textContent = !Number.isFinite(v.dist_cm) ? "–" : v.dist_cm < 0 ? "no echo" : `${Math.round(v.dist_cm)} cm`;
  $("dDesc").textContent =
    !Number.isFinite(v.dist_cm)
      ? "Ultrasonic data unavailable"
      : v.dist_cm >= 5 && v.dist_cm < PRESENCE_CM
      ? `Ultrasonic presence detected (< ${PRESENCE_CM} cm)`
      : `No ultrasonic presence detected (< ${PRESENCE_CM} cm threshold)`;
  $("t").textContent = Number.isFinite(v.room_t) ? `${Math.round(v.room_t)} °C` : "– °C";
  $("rh").textContent = Number.isFinite(v.room_rh) ? `${Math.round(v.room_rh)} %` : "– %";
  $("snd").textContent = Number.isFinite(v.sound_p2p) ? `${v.sound_p2p} p2p` : "– p2p";

  // แถบระดับเสียงและข้อความ quiet / normal / loud
  const sndP2p = Number.isFinite(v.sound_p2p) ? v.sound_p2p : null;
  const sndAvailable = sndP2p !== null;
  const sndPct = sndAvailable ? Math.min(100, Math.max(0, Math.round((sndP2p / SOUND_MAX_P2P) * 100))) : 0;
  $("sndBar").style.width = `${sndPct}%`;
  const sndLvl = sndAvailable ? soundLevel(sndP2p) : null;
  $("sndBar").classList.toggle("is-loud", sndLvl === "loud");
  $("sndState").textContent = !sndAvailable ? "Sound data unavailable"
    : sndLvl === "loud" ? "High sound level (AI input; alerts are not paused)"
    : sndLvl === "quiet" ? "Quiet sound level (AI input)"
    : "Normal sound level (AI input)";
  // แถบความชื้น, RSSI และจำนวนครั้งที่ PIR ทำงาน
  const rhPct = Number.isFinite(v.room_rh) ? Math.min(100, Math.max(0, Math.round(v.room_rh))) : 0;
  $("rhBar").style.width = `${rhPct}%`;
  $("rssi").textContent = Number.isFinite(v.rssi) ? `${v.rssi} dBm` : "– dBm";
  $("pirCount").textContent = Number.isFinite(v.motion_count) ? `${v.motion_count} ISR` : "– ISR";

  // กราฟน้ำหนักและกราฟห้อง
  if (historyRows.length) {
    renderWeightChart(historyRows);

    // อัปเดตกราฟอุณหภูมิ/ความชื้น แล้วให้แถบเลื่อนคำนวณช่วงใหม่
    if (chartRoom) {
      chartRoom.data.labels = historyRows.map((r) => r.time);
      chartRoom.data.datasets[0].data = historyRows.map((r) => r.temp);
      chartRoom.data.datasets[1].data = historyRows.map((r) => r.rh);
      if (roomScroller) roomScroller.refresh();
      else chartRoom.update("none");
    }
  }
}

// รับข้อมูลชุดใหม่: อัปเดตส่วนหัว แล้ววาดหน้าที่เปิดอยู่
function updateAll(v, historyRows = []) {
  lastSensorPayload = v;
  $("seqBadge").textContent = `SEQ #${v.seq ?? 0}`;
  $("lastUpdate").textContent = "UPDATED: " + new Date(v.ts).toLocaleTimeString("en-GB");
  updateDeviceOnlineStatus();

  // วาดเฉพาะหน้าที่เปิดอยู่
  if (currentPage === "dashboard") {
    renderDashboardPage(v);
  } else if (currentPage === "sensors") {
    renderSensorsPage(v, historyRows);
  }
}

// ============================================================================
// 4. DATA SOURCE: Firebase จริง (ถ้าไม่มี config.js จะแสดง MOCK_DATA แทน)
// ============================================================================
const FB_SDK = "https://www.gstatic.com/firebasejs/10.12.2";
const AI_P_UP = 0.70;
const AI_P_DOWN = 0.62;
const DAY_MS = 24 * 60 * 60 * 1000;

// ตัวช่วยเรื่องเวลา: แปลงเป็นนาฬิกา, หาเวลาเริ่มวัน, รวม ml
const clock = (ts, withSec = false) =>
  new Date(ts).toLocaleTimeString("en-GB", withSec
    ? { hour: "2-digit", minute: "2-digit", second: "2-digit" }
    : { hour: "2-digit", minute: "2-digit" });
const startOfDay = (ts) => { const d = new Date(ts); d.setHours(0, 0, 0, 0); return d.getTime(); };
const sumMl = (rows) => Math.round(rows.reduce((s, d) => s + (d.ml || 0), 0));

// ตรวจจับการดื่มจากน้ำหนักที่หายไป (พอร์ตจาก gateway/drink_detect.h ใช้ตัวเลขชุดเดียวกัน)
//   น้ำหนักนิ่งใหม่ ต่ำกว่าน้ำหนักนิ่งก่อนหน้า >= drinkMinG → ดื่มไป (ก่อน - หลัง) ml  (น้ำ 1 g ≈ 1 ml)
const DRINK_CFG = { cupMinG: 10, stableG: 5, stableCount: 2, drinkMinG: 15, drinkMaxG: 600, refillMinG: 30, sipMinG: 5 };

function detectDrinks(rows, cfg = DRINK_CFG) {
  const out = [], refills = [];
  let present = false, lifted = false, run = 0, last = NaN, ref = NaN, total = 0, day = null;
  for (const r of rows) {
    const w = r.weight_g;
    if (typeof w !== "number" || Number.isNaN(w)) continue;
    const d0 = startOfDay(r.ts);
    if (d0 !== day) { day = d0; total = 0; }
    if (w < cfg.cupMinG) { if (present) lifted = true; present = false; run = 0; last = w; continue; }   // ยกแก้ว ไม่นับ (จำไว้ว่ายกแล้ว)
    if (!present) { present = true; run = 0; last = NaN; }
    if (!Number.isNaN(last) && Math.abs(w - last) <= cfg.stableG) run++; else run = 0;
    const prev = last; last = w;
    if (run < cfg.stableCount) continue;                                       // ยังไม่นิ่ง
    const level = (w + prev) / 2;
    if (Number.isNaN(ref)) { ref = level; lifted = false; continue; }
    const d = ref - level;
    if (d >= cfg.drinkMinG && d <= cfg.drinkMaxG) {
      total += d;
      out.push({ ts: r.ts, ml: d, w_from: ref, w_to: level, ml_today: total });
      ref = level; lifted = false;
    } else if (-d >= cfg.refillMinG) {
      refills.push({ ts: r.ts, ml: -d, w_from: ref, w_to: level });            // น้ำหนักเพิ่ม = เติมน้ำ
      ref = level; lifted = false;
    } else if (d > cfg.drinkMaxG) {
      ref = level; lifted = false;                                             // เปลี่ยนแก้ว
    } else if (lifted) {
      lifted = false;                                                          // ยกแก้วขึ้นแล้ววางกลับ แต่น้ำลดไม่ถึง drinkMinG
      if (d >= cfg.sipMinG) {                                                  // จิบเล็ก มีหลักฐานการยกแก้ว นับเลย
        total += d;
        out.push({ ts: r.ts, ml: d, w_from: ref, w_to: level, ml_today: total });
        ref = level;
      } else if (d <= 0) ref = level;                                          // ไม่ลด/เพิ่มนิดหน่อย ตั้งฐานใหม่
    } else if (Math.abs(d) < cfg.stableG) {
      ref = level;                                                             // ค่าเลื่อนช้า
    }
  }
  return { drinks: out, refills };
}

// สร้างข้อมูลหน้าเว็บจากข้อมูลจำลอง (ตรวจการดื่มจากประวัติน้ำหนัก)
function buildMockView() {
  const rows = MOCK_DATA.history;
  const now = Date.now();
  const { drinks, refills } = detectDrinks(rows);
  return {
    ...MOCK_DATA,
    ts: now,
    weight_g: rows[rows.length - 1].weight_g,
    ...drinkStats(drinks, now, refills),
  };
}

// สรุปจากรายการดื่ม (ใช้ทั้ง mock และ Firebase)
function drinkStats(drinks, now = Date.now(), refills = []) {
  const last = drinks.length ? drinks[drinks.length - 1] : null;
  const today0 = startOfDay(now);
  return {
    daily_ml: sumMl(drinks.filter((d) => d.ts >= today0)),
    hourly_rate: sumMl(drinks.filter((d) => d.ts >= now - 60 * 60 * 1000)),
    last_sip_ts: last ? last.ts : null,
    last_sip_ml: last ? Math.round(last.ml) : null,
    // Recent Drinks: รวมการดื่มกับการเติมน้ำ เรียงใหม่สุดก่อน
    sips: [
      ...drinks.map((d) => sipRow(d, "drink")),
      ...refills.map((d) => sipRow(d, "refill")),
    ].sort((a, b) => (b.ts ?? 0) - (a.ts ?? 0)).slice(0, 6),
  };
}

// แปลงการดื่ม 1 ครั้งเป็นแถวในรายการ (เวลา, ml, น้ำหนักก่อน → หลัง)
function sipRow(d, type = "drink") {
  return {
    type,
    ts: d.ts,
    time: clock(d.ts),
    ml: Math.round(d.ml),
    note: typeof d.w_from === "number" && typeof d.w_to === "number"
      ? `${Math.round(d.w_from)} g → ${Math.round(d.w_to)} g`
      : `Today ${Math.round(d.ml_today ?? 0).toLocaleString()} ml`,
  };
}

function runMock(reason) {
  isMockMode = true;
  const nodeTrigger = $("nodeTrigger");
  if (nodeTrigger) nodeTrigger.disabled = true;      // โหมดจำลองมี coaster-01 อันเดียว
  $("status").textContent = `MOCK DATA MODE (${reason})`;
  updateAll(buildMockView(), MOCK_DATA.history);
}

// รวมข้อมูลล่าสุดกับประวัติการดื่ม เป็นข้อมูลที่หน้าเว็บใช้
function toView(latest, drinks, refills = []) {
  const now = Date.now();
  const today0 = startOfDay(now);
  const stats = drinkStats(drinks, now, refills);
  // ยอดดื่มของแต่ละวัน 7 วันที่ผ่านมา
  const week = [];
  for (let i = 7; i >= 1; i--) {
    const from = today0 - i * DAY_MS;
    week.push(sumMl(drinks.filter((d) => d.ts >= from && d.ts < from + DAY_MS)));
  }
  // แปลง ai_p เป็นระดับความเสี่ยง และแปลงสถานะป้ายเตือน
  const p = latest.ai_p;
  return {
    ...latest,
    daily_ml: Math.round(latest.ml_today ?? 0),
    hourly_rate: stats.hourly_rate,
    last_sip_ts: stats.last_sip_ts,
    last_sip_ml: stats.last_sip_ml,
    ai_risk: !Number.isFinite(p) ? null : p >= AI_P_UP ? "high" : p > AI_P_DOWN ? "moderate" : "normal",
    alert_state: latest.estop ? "estop" : latest.line_sent ? "line_sent" : latest.sign_up ? "servo_up" : "idle",
    week_ml: drinks.length ? week : [],
    sips: stats.sips,
  };
}

// /latest แยกตาม node: { "1": {...}, "2": {...} } (gateway รุ่นเก่าเขียนเป็นก้อนเดียว ไม่มี key ตัวเลข → ถือเป็น node นั้น node เดียว)
function splitLatest(val) {
  const out = {};
  if (!val || typeof val !== "object") return out;
  for (const [k, v] of Object.entries(val)) {
    if (/^\d+$/.test(k) && v && typeof v === "object") out[k] = v;
  }
  if (!Object.keys(out).length && val.node_id !== undefined) out[String(val.node_id)] = val;
  return out;
}

// ตัวเลือก node + ข้อมูลของทุก node (ใช้ทั้ง Firebase จริงและโหมดทดสอบ ?test)
function createNodeView() {
  let latest = null;          // ค่าล่าสุดของ node ที่เลือก
  let latestAll = {};         // ค่าล่าสุดของทุก node: { "1": {...}, "2": {...} }
  let selected = new URLSearchParams(location.search).get("node");   // ?node=2 เปิดหน้านี้ที่ node นั้นเลย
  if (!selected) { try { selected = localStorage.getItem("sc.node"); } catch (e) { selected = null; } }
  let drinks = [];
  let refills = [];
  let history = [];
  // /drinks /refills /readings รวมทุก node ไว้ในที่เดียว กรองเอาเฉพาะ node ที่เลือก (ข้อมูลเก่าไม่มี node_id = node 1)
  const ofNode = (r) => String(r.node_id ?? 1) === selected;
  const render = () => {
    if (latest) updateAll(toView(latest, drinks.filter(ofNode), refills.filter(ofNode)), history.filter(ofNode));
  };

  const nodeIds = () => Object.keys(latestAll).sort((a, b) => Number(a) - Number(b));
  // dropdown เลือก node: ปุ่ม pill + รายการ (จุดเขียว/แดง = online/offline, ป้าย sim = node จำลอง)
  const trigger = $("nodeTrigger");
  const menu = $("nodeMenu");
  const CHECK_SVG = '<svg class="node-check" viewBox="0 0 16 16" aria-hidden="true"><path d="M3.5 8.5l3 3 6-7" fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round" stroke-linejoin="round"/></svg>';
  const isOff = (v) => !v.ts || serverNow() - v.ts > OFFLINE_TIMEOUT_MS;
  const menuOpen = () => menu && !menu.hidden;
  const closeMenu = (focusTrigger) => {
    if (!menuOpen()) return;
    menu.hidden = true;
    trigger.setAttribute("aria-expanded", "false");
    if (focusTrigger) trigger.focus();
  };
  const refreshNodeSelect = () => {
    if (!trigger) return;
    const ids = nodeIds();
    $("nodeTriggerText").textContent = `Node ${selected}`;
    trigger.disabled = ids.length < 2;          // node เดียว ไม่มีอะไรให้เลือก
    if (menuOpen()) return;                       // เปิดอยู่ ไม่สร้างใหม่ (focus จะหลุด)
    menu.innerHTML = "";
    for (const id of ids) {
      const v = latestAll[id];
      const li = document.createElement("li");
      li.className = "node-option";
      li.setAttribute("role", "option");
      li.setAttribute("aria-selected", String(id === selected));
      li.tabIndex = -1;
      li.dataset.id = id;
      const dot = document.createElement("span");
      dot.className = `node-dot ${isOff(v) ? "is-offline" : "is-online"}`;
      dot.title = isOff(v) ? "Offline" : "Online";
      const label = document.createElement("span");
      label.textContent = `Node ${id}`;
      const meta = document.createElement("span");
      meta.className = "node-meta";
      if (v.sim) {
        const tag = document.createElement("span");
        tag.className = "node-tag";
        tag.textContent = "sim";
        meta.appendChild(tag);
      }
      if (id === selected) meta.insertAdjacentHTML("beforeend", CHECK_SVG);
      li.append(dot, label, meta);
      li.addEventListener("click", () => chooseNode(id));
      menu.appendChild(li);
    }
  };
  const applyLatest = () => {
    latest = latestAll[selected];
    isMockMode = false;
    lastTelemetryTs = latest.ts || serverNow();
    currentNodeId = latest.node_id ?? selected;
    isDemoSpeed = Boolean(latest.demo);
    currentIsSim = Boolean(latest.sim);
    updateDeviceOnlineStatus();
    render();
  };
  function chooseNode(id) {
    closeMenu(true);
    if (id === selected) return;
    selected = id;
    try { localStorage.setItem("sc.node", selected); } catch (e) { /* ไม่มี storage ก็ไม่เป็นไร */ }
    refreshNodeSelect();
    applyLatest();
  }
  if (trigger && menu) {
    trigger.addEventListener("click", () => {
      if (menuOpen()) { closeMenu(false); return; }
      refreshNodeSelect();                        // สร้างรายการใหม่ให้สถานะ online/offline เป็นปัจจุบัน
      menu.hidden = false;
      trigger.setAttribute("aria-expanded", "true");
      (menu.querySelector('[aria-selected="true"]') || menu.firstElementChild)?.focus();
    });
    menu.addEventListener("keydown", (e) => {
      const items = [...menu.children];
      const i = items.indexOf(document.activeElement);
      if (e.key === "ArrowDown") { e.preventDefault(); items[(i + 1) % items.length].focus(); }
      else if (e.key === "ArrowUp") { e.preventDefault(); items[(i - 1 + items.length) % items.length].focus(); }
      else if (e.key === "Enter" || e.key === " ") { e.preventDefault(); if (i >= 0) chooseNode(items[i].dataset.id); }
      else if (e.key === "Escape") { closeMenu(true); }
      else if (e.key === "Tab") { closeMenu(false); }
    });
    document.addEventListener("click", (e) => {
      if (!$("nodePicker").contains(e.target)) closeMenu(false);
    });
  }

  return {
    // รับ /latest ทั้งก้อน (ทุก node)
    setLatest(val) {
      latestAll = splitLatest(val);
      const ids = nodeIds();
      if (!ids.length) {
        latest = null;
        lastTelemetryTs = null;
        $("status").textContent = "CONNECTED, WAITING FOR /latest DATA";
        updateDeviceOnlineStatus();
        return;
      }
      if (!selected || !latestAll[selected]) selected = ids[0];
      refreshNodeSelect();
      applyLatest();
    },
    setDrinks(rows) { drinks = rows; render(); },
    setRefills(rows) { refills = rows; render(); },
    setHistory(rows) { history = rows; render(); },
  };
}

// ============================================================================
// หน้า login (E5): แสดงเมื่อ database rules ไม่ให้อ่านแบบไม่ล็อกอิน
// ============================================================================
const AUTH_ERRORS_TH = {
  "auth/invalid-credential": "อีเมลหรือรหัสผ่านไม่ถูกต้อง ลองใหม่อีกครั้ง",
  "auth/invalid-login-credentials": "อีเมลหรือรหัสผ่านไม่ถูกต้อง ลองใหม่อีกครั้ง",
  "auth/wrong-password": "รหัสผ่านไม่ถูกต้อง ลองใหม่อีกครั้ง",
  "auth/user-not-found": "ไม่พบบัญชีนี้ในระบบ ตรวจสอบอีเมลอีกครั้ง",
  "auth/invalid-email": "รูปแบบอีเมลไม่ถูกต้อง",
  "auth/missing-password": "กรุณากรอกรหัสผ่าน",
  "auth/user-disabled": "บัญชีนี้ถูกปิดใช้งาน ติดต่อผู้ดูแลระบบ",
  "auth/too-many-requests": "ลองเข้าสู่ระบบผิดหลายครั้งเกินไป กรุณารอสักครู่แล้วลองใหม่",
  "auth/network-request-failed": "เชื่อมต่ออินเทอร์เน็ตไม่ได้ ตรวจสอบการเชื่อมต่อแล้วลองใหม่",
  "auth/operation-not-allowed": "ยังไม่ได้เปิดการล็อกอินด้วยอีเมลใน Firebase Console",
};
const authErrorTh = (code) => AUTH_ERRORS_TH[code] || `เข้าสู่ระบบไม่สำเร็จ (${code || "unknown"}) ลองใหม่อีกครั้ง`;

function showLogin() {
  if (!$("login").hidden) return;
  $("login").hidden = false;
  document.body.classList.add("login-open");
  setLoginLoading(false);
  setTimeout(() => ($("email").value ? $("pass") : $("email")).focus(), 50);
}
function hideLogin() {
  $("login").hidden = true;
  document.body.classList.remove("login-open");
  setLoginLoading(false);
  loginError("");
  $("pass").value = "";
}
function setLoginLoading(on) {
  const btn = $("loginBtn");
  btn.disabled = on;
  btn.classList.toggle("is-loading", on);
  btn.querySelector(".login-btn-text").textContent = on ? "กำลังเข้าสู่ระบบ..." : "เข้าสู่ระบบ";
  $("email").readOnly = on;
  $("pass").readOnly = on;
}
function loginError(msg, field) {
  const box = $("loginError");
  document.querySelectorAll(".login-input.is-invalid").forEach((el) => el.classList.remove("is-invalid"));
  box.hidden = !msg;
  box.textContent = msg || "";
  if (!msg) return;
  box.classList.remove("shake");
  void box.offsetWidth;                       // restart animation
  box.classList.add("shake");
  if (field) {
    $(field).closest(".login-input").classList.add("is-invalid");
    $(field).focus();
  }
}
function initLoginUi() {
  if (!$("login")) return;
  $("passToggle").addEventListener("click", () => {
    const show = $("pass").type === "password";
    $("pass").type = show ? "text" : "password";
    $("passToggle").setAttribute("aria-pressed", String(show));
    $("passToggle").setAttribute("aria-label", show ? "ซ่อนรหัสผ่าน" : "แสดงรหัสผ่าน");
  });
  ["email", "pass"].forEach((id) => $(id).addEventListener("input", () => {
    $(id).closest(".login-input").classList.remove("is-invalid");
  }));
}

async function startLive() {
  initLoginUi();
  $("status").textContent = "CONNECTING TO FIREBASE...";
  let firebaseConfig;
  try {
    ({ firebaseConfig } = await import("./config.js"));
  } catch (e) {
    // ไม่มี config.js (เช่น deploy จาก GitHub Actions เพราะไฟล์ถูก gitignore):
    // Firebase Hosting ให้ config ของโปรเจกต์ที่ /__/firebase/init.json อัตโนมัติ
    try {
      const res = await fetch("/__/firebase/init.json", { cache: "no-store" });
      if (!res.ok) throw new Error("HTTP " + res.status);
      firebaseConfig = await res.json();
      if (!firebaseConfig.databaseURL && firebaseConfig.projectId) {
        firebaseConfig.databaseURL = `https://${firebaseConfig.projectId}-default-rtdb.asia-southeast1.firebasedatabase.app`;
      }
    } catch (e2) {
      runMock("no config.js: copy config.example.js to config.js");
      return;
    }
  }

  // โหลด Firebase SDK (app, database, auth) แล้วเชื่อมต่อ
  const [{ initializeApp }, fdb, fauth] = await Promise.all([
    import(`${FB_SDK}/firebase-app.js`),
    import(`${FB_SDK}/firebase-database.js`),
    import(`${FB_SDK}/firebase-auth.js`),
  ]);
  const { getDatabase, ref, onValue, query, orderByChild, startAt } = fdb;
  const { getAuth, onAuthStateChanged, signInWithEmailAndPassword, signOut } = fauth;
  const app = initializeApp(firebaseConfig);
  const db = getDatabase(app);
  const auth = getAuth(app);

  // ตัวจัดการหลาย node และรายการ listener ที่ต้องยกเลิกตอนเปลี่ยนผู้ใช้
  const nodes = createNodeView();
  let unsubs = [];

  // อ่าน Firebase ไม่ได้: ถ้าไม่มีสิทธิ์ให้ขึ้นหน้าล็อกอิน ไม่งั้นแสดง error
  const onErr = (err) => {
    lastTelemetryTs = null;
    updateDeviceOnlineStatus();
    if (String(err.code || err.message).toLowerCase().includes("permission")) {
      showLogin();
      $("status").textContent = "LOGIN REQUIRED (database rules)";
    } else {
      $("status").textContent = "FIREBASE ERROR: " + err.message;
    }
  };

  $("loginForm").addEventListener("submit", async (e) => {
    e.preventDefault();
    const email = $("email").value.trim();
    const pass = $("pass").value;
    if (!email || !pass) {
      loginError(!email ? "กรุณากรอกอีเมล" : "กรุณากรอกรหัสผ่าน", !email ? "email" : "pass");
      return;
    }
    loginError("");
    setLoginLoading(true);
    try {
      await signInWithEmailAndPassword(auth, email, pass);
      // สำเร็จ: onAuthStateChanged จะซ่อนหน้า login เอง
    } catch (err) {
      setLoginLoading(false);
      const field = ["auth/invalid-email", "auth/user-not-found"].includes(err.code) ? "email" : "pass";
      loginError(authErrorTh(err.code), field);
      $("status").textContent = "LOGIN FAILED: " + err.code;
    }
  });
  $("logout").addEventListener("click", (e) => { e.preventDefault(); signOut(auth); });

  // ดึงส่วนต่างเวลาเครื่องกับ server เพื่อคำนวณ Online/Offline ให้ตรง
  onValue(ref(db, ".info/serverTimeOffset"), (snap) => {
    serverTimeOffsetMs = Number(snap.val()) || 0;
    updateDeviceOnlineStatus();
  });

  // เมื่อผู้ใช้ล็อกอิน/ออก: ยกเลิก listener เดิม แล้วเริ่มฟังข้อมูลใหม่
  onAuthStateChanged(auth, (user) => {
    unsubs.forEach((u) => u());
    unsubs = [];
    hideLogin();
    $("who").hidden = !user;
    $("whoEmail").textContent = user ? user.email : "";

    // 1) ค่าล่าสุดของทุก node จาก /latest/<node_id> แล้วแสดงเฉพาะ node ที่เลือก
    unsubs.push(onValue(ref(db, "latest"), (snap) => nodes.setLatest(snap.val()), onErr));

    // 2) การดื่มย้อนหลัง 7 วัน + วันนี้ จาก /drinks (หน้า Hydration)
    if (currentPage === "dashboard") {
      const since = startOfDay(Date.now()) - 7 * DAY_MS;
      unsubs.push(onValue(query(ref(db, "drinks"), orderByChild("ts"), startAt(since)), (snap) => {
        const rows = [];
        snap.forEach((c) => { rows.push(c.val()); });
        nodes.setDrinks(rows);
      }, onErr));

      // การเติมน้ำ จาก /refills (แสดงรวมใน Recent Drinks)
      unsubs.push(onValue(query(ref(db, "refills"), orderByChild("ts"), startAt(since)), (snap) => {
        const rows = [];
        snap.forEach((c) => { rows.push(c.val()); });
        nodes.setRefills(rows);
      }, onErr));
    }

    // 3) กราฟย้อนหลังเฉพาะภายในวันนี้ (ตั้งแต่ 00:00) จาก /readings (หน้า Sensors)
    if (currentPage === "sensors") {
      const todayStart = startOfDay(Date.now());
      unsubs.push(onValue(query(ref(db, "readings"), orderByChild("ts"), startAt(todayStart)), (snap) => {
        const rows = [];
        snap.forEach((c) => {
          const r = c.val();
          rows.push({ ts: r.ts, time: clock(r.ts, true), weight_g: r.weight_g, temp: r.room_t, rh: r.room_rh, node_id: r.node_id });
        });
        nodes.setHistory(rows);
      }, onErr));
    }
  });
}

// ============================================================================
// โหมดทดสอบ: เปิด index.html?test (หรือ sensors.html?test) ไม่ต้องมี Firebase หรือ gateway
// สร้างข้อมูลปลอม 3 node วิ่งผ่านโค้ดเลือก node ตัวเดียวกับของจริง: node 1 จริง, node 2 จำลอง, node 3 จำลองที่ offline
// ============================================================================
function runTestMode() {
  isTestMode = true;
  const nodes = createNodeView();
  const STEP_MS = 2 * 60 * 1000;                  // ค่าหนึ่งจุดทุก 2 นาที
  const now = Date.now();
  const today0 = startOfDay(now);
  const specs = [
    { id: 1, sim: false, every: 10, sip: 55, ageMs: 0, ai_p: 0.58 },            // ดื่มทุก ~20 นาที
    { id: 2, sim: true,  every: 15, sip: 40, ageMs: 0 },                         // ดื่มทุก ~30 นาที
    { id: 3, sim: true,  every: 22, sip: 50, ageMs: 6 * 60 * 1000 },             // ข้อมูลสุดท้ายเมื่อ 6 นาทีก่อน = offline
  ];
  let seed = 7;
  const rnd = () => ((seed = (seed * 1664525 + 1013904223) >>> 0) / 4294967296) * 2 - 1;   // -1..1

  const state = {};
  const allDrinks = [], allRefills = [], allHistory = [];
  for (const sp of specs) {
    const end = now - sp.ageMs;
    const n = Math.floor((5 * 60 * 60 * 1000) / STEP_MS);        // ย้อนหลัง 5 ชม.
    let level = 330, mlToday = 0, lastDrink = null, lastW = 0;
    for (let k = 0; k <= n; k++) {
      const ts = end - (n - k) * STEP_MS;
      if (k > 0 && k % sp.every === 0) {                          // วางแก้วกลับ น้ำลด (หรือเติมน้ำถ้าเหลือน้อย)
        const wFrom = level;
        level -= sp.sip + rnd() * 8;
        if (level < 100) {
          allRefills.push({ ts, node_id: sp.id, ml: 330 - level, w_from: level, w_to: 330, sim: sp.sim });
          level = 330;
        } else {
          if (ts >= today0) mlToday += wFrom - level;
          allDrinks.push({ ts, node_id: sp.id, ml: wFrom - level, w_from: wFrom, w_to: level, ml_today: mlToday, sim: sp.sim });
          lastDrink = ts;
        }
      }
      const lifted = k % sp.every === sp.every - 1;               // ยกแก้วขึ้นดื่ม 1 ค่า
      lastW = lifted ? 0 : level + rnd() * 1.2;
      allHistory.push({ ts, time: clock(ts, true), weight_g: lastW, temp: 29 + rnd(), rh: 60 + rnd() * 3, node_id: sp.id });
    }
    // 7 วันก่อนหน้า: วันละ ~6 ครั้ง (ให้กราฟรายสัปดาห์ของแต่ละ node ไม่เหมือนกัน)
    for (let d = 1; d <= 7; d++) {
      for (let j = 0; j < 6; j++) {
        const ts = today0 - d * DAY_MS + (8 + j * 2) * 60 * 60 * 1000;
        allDrinks.push({ ts, node_id: sp.id, ml: 120 + 60 * (rnd() + 1) + sp.id * 15, w_from: 330, w_to: 200, ml_today: 0, sim: sp.sim });
      }
    }
    state[sp.id] = { sp, level, mlToday, lastDrink, lastW, seq: 100 + sp.id * 50 };
  }
  allDrinks.sort((a, b) => a.ts - b.ts);
  allRefills.sort((a, b) => a.ts - b.ts);

  // สร้างค่าล่าสุดจำลองของแต่ละ node
  const latestOf = () => {
    const out = {};
    for (const sp of specs) {
      const st = state[sp.id];
      const ts = Date.now() - sp.ageMs;
      const v = {
        node_id: sp.id, seq: ++st.seq, ts,
        weight_g: Math.round(st.lastW * 10) / 10, dist_cm: 30 + Math.round(rnd() * 3), batt_mv: 4100 - sp.id * 90, rssi: -48 - sp.id * 6,
        room_t: 29, room_rh: 61, sound_p2p: 80 + sp.id * 30, motion_count: 12 * sp.id,
        cup: true, ml_today: Math.round(st.mlToday),
        mins_since_drink: st.lastDrink ? Math.round((ts - st.lastDrink) / 60000) : 0,
        sign_up: false, present: true, estop: false, line_sent: false, pkts_retried: 3 * sp.id,
      };
      if (sp.sim) v.sim = true;
      if (sp.ai_p !== undefined) v.ai_p = sp.ai_p;
      out[sp.id] = v;
    }
    return out;
  };

  nodes.setDrinks(allDrinks);
  nodes.setRefills(allRefills);
  nodes.setHistory(allHistory);
  nodes.setLatest(latestOf());
  // ค่าล่าสุดของ node 1, 2 ขยับทุก 5 วิ (ts ใหม่) node 3 ค้างไว้ให้เห็นเป็น offline
  setInterval(() => nodes.setLatest(latestOf()), 5000);
}

// ดูหน้าตา login โดยไม่ต้องมี Firebase: index.html?test&login
// (รหัสผ่าน "demo" = ผ่าน, อย่างอื่น = แสดงข้อความ error)
function previewLogin() {
  initLoginUi();
  showLogin();
  $("loginForm").addEventListener("submit", (e) => {
    e.preventDefault();
    if (!$("email").value.trim() || !$("pass").value) {
      loginError(!$("email").value.trim() ? "กรุณากรอกอีเมล" : "กรุณากรอกรหัสผ่าน", !$("email").value.trim() ? "email" : "pass");
      return;
    }
    loginError("");
    setLoginLoading(true);
    setTimeout(() => {
      if ($("pass").value === "demo") hideLogin();
      else { setLoginLoading(false); loginError(authErrorTh("auth/invalid-credential"), "pass"); }
    }, 1200);
  });
}

// เปิดด้วย ?test = ใช้ข้อมูลทดสอบ, ปกติ = ต่อ Firebase (โหลดไม่ได้ก็ใช้ข้อมูลจำลอง)
if (new URLSearchParams(location.search).has("test")) {
  runTestMode();
  if (new URLSearchParams(location.search).has("login")) previewLogin();
}
else startLive().catch((err) => runMock("Firebase SDK failed to load: " + err.message));