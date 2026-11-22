// tamacode: Codex-pet desk companion for the Waveshare ESP32-S3-Touch-AMOLED-1.75.
// Shows AI usage limits (fed by the Mac-side bridge) as rings around an animated pet.
#include <Arduino.h>
#include <ArduinoJson.h>
#include <Wire.h>
#include <esp_partition.h>

#include "Arduino_GFX_Library.h"
#include "TouchDrvCSTXXX.hpp"
#define XPOWERS_CHIP_AXP2101
#include "XPowersLib.h"
#include "pin_config.h"

#if __has_include("secrets.h")
#include <HTTPClient.h>
#include <WiFi.h>

#include "secrets.h"
#define HAVE_WIFI 1
#endif

// ---------------------------------------------------------------- display
static Arduino_DataBus *bus = new Arduino_ESP32QSPI(LCD_CS, LCD_SCLK, LCD_SDIO0, LCD_SDIO1, LCD_SDIO2, LCD_SDIO3);
static Arduino_CO5300 *gfx = new Arduino_CO5300(bus, LCD_RESET, 0, LCD_WIDTH, LCD_HEIGHT, 6, 0, 0, 0);
static Arduino_Canvas *cv;  // static layer (rings + text); the pet is blitted over it
static uint16_t *bg;        // == cv framebuffer

static const int W = LCD_WIDTH, H = LCD_HEIGHT, CX = W / 2, CY = H / 2;
static const int PET_RW = 288, PET_RH = 312;  // 192x208 cell scaled by 3/2
static const int PET_X = CX - PET_RW / 2, PET_Y = CY - PET_RH / 2;
static uint16_t *petRect, *petBg;

static const uint16_t C_BLACK = 0x0000, C_WHITE = 0xFFFF, C_TRACK = 0x2104, C_DIM = 0x8410;
static const uint16_t C_GREEN = 0x07E0, C_YELLOW = 0xFFE0, C_RED = 0xF800, C_BLUE = 0x041F;

// ---------------------------------------------------------------- battery + link status
static volatile uint32_t lastDataMs = 0;
static volatile uint8_t dataSrc = 0;  // 1 = USB serial, 2 = Wi-Fi
static bool batPresent = false, batCharging = false, vbusIn = false;
static int batPct = 0;
static uint32_t statusKey = 0;  // changes when something shown in the status line changes

static bool linkFresh() { return lastDataMs && millis() - lastDataMs < 15000; }

// ---------------------------------------------------------------- pet blob
enum PetState : uint8_t { IDLE, RUN_R, RUN_L, WAVE, JUMP, FAILED, WAITING, RUNNING, REVIEW, LOOK_R, LOOK_L, N_STATES };

struct Pet {
  bool ok = false;
  uint16_t w = 0, h = 0, n = 0;
  uint16_t frames[16] = {};
  const uint16_t *start[16] = {};
} pet;

static bool petInit() {
  const esp_partition_t *p = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x40, "pet");
  if (!p) return false;
  const void *ptr = nullptr;
  esp_partition_mmap_handle_t handle;
  if (esp_partition_mmap(p, 0, p->size, ESP_PARTITION_MMAP_DATA, &ptr, &handle) != ESP_OK) return false;
  const uint8_t *b = (const uint8_t *)ptr;
  if (memcmp(b, "PETB", 4) != 0) return false;
  memcpy(&pet.w, b + 4, 2);
  memcpy(&pet.h, b + 6, 2);
  memcpy(&pet.n, b + 8, 2);
  if (pet.n == 0 || pet.n > 16 || pet.w != 192 || pet.h != 208) return false;
  size_t off = 10 + 2 * pet.n;
  for (int i = 0; i < pet.n; i++) {
    memcpy(&pet.frames[i], b + 10 + 2 * i, 2);
    pet.start[i] = (const uint16_t *)(b + off);
    off += (size_t)pet.frames[i] * pet.w * pet.h * 2;
  }
  return off <= p->size;
}

// ---------------------------------------------------------------- shared data
struct Item {
  char name[12];
  char label[20];
  float used;
  uint32_t resetIn;  // seconds, at receive time
  uint32_t rxMs;
};
struct Data {
  Item items[12];
  uint8_t n = 0;
  char activity[12] = "idle";
  bool ok = false;
};
static Data data;
static portMUX_TYPE dataMux = portMUX_INITIALIZER_UNLOCKED;
static volatile uint32_t dataVersion = 0;

static void applyJson(const char *json, uint8_t src) {
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, json);
  if (err) { Serial.printf("json error: %s\n", err.c_str()); return; }
  Data d;
  d.ok = doc["ok"] | false;
  strlcpy(d.activity, doc["activity"] | "idle", sizeof d.activity);
  for (JsonObject p : doc["providers"].as<JsonArray>()) {
    for (JsonObject w : p["windows"].as<JsonArray>()) {
      if (d.n >= 12) break;
      Item &it = d.items[d.n++];
      strlcpy(it.name, p["name"] | "?", sizeof it.name);
      strlcpy(it.label, w["label"] | "", sizeof it.label);
      it.used = w["used"] | 0.0f;
      it.resetIn = w["resetIn"] | 0;
      it.rxMs = millis();
    }
  }
  Serial.printf("data: ok=%d n=%u act=%s\n", d.ok, d.n, d.activity);
  lastDataMs = millis();
  dataSrc = src;
  portENTER_CRITICAL(&dataMux);
  data = d;
  dataVersion++;
  portEXIT_CRITICAL(&dataMux);
}

// ---------------------------------------------------------------- static layer
// Pixel-art look: the built-in 5x7 font scaled by whole numbers, blocky gauges on a 10 px grid.
#define RGB565(r, g, b) ((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3)))
static const uint16_t P_WHITE = RGB565(214, 220, 235), P_DIM = RGB565(112, 120, 140), P_TRACK = RGB565(26, 30, 42);
static const uint16_t P_GREEN = RGB565(72, 168, 112), P_YELLOW = RGB565(212, 172, 78), P_RED = RGB565(206, 92, 88);
static const uint16_t P_BLUE = RGB565(88, 150, 214);

// The UI shows what is LEFT (100% -> 0%). Colour by remaining share.
static uint16_t leftColor(float left) { return left > 40 ? P_GREEN : left > 15 ? P_YELLOW : P_RED; }
static float leftOf(const Item &it) { return it.used < 0 ? -1 : (it.used > 100 ? 0 : 100 - it.used); }

// Pixel text. (x, y) = top-left of the first glyph for align 0; centre / right edge for 1 / 2.
static void pt(const char *s, int x, int y, int size, uint16_t color, int align = 1) {
  int w = (int)strlen(s) * 6 * size - size;  // 5 px glyph + 1 px gap, minus trailing gap
  int px = align == 1 ? x - w / 2 : align == 2 ? x - w : x;
  cv->setFont((const GFXfont *)NULL);
  cv->setTextSize(size);
  cv->setTextColor(color);
  cv->setCursor(px, y);
  cv->print(s);
}

// Gauge ring made of 8 px blocks on a 10 px grid, lit clockwise from 12 o'clock.
static void drawDial(float frac, bool show, int override = 0) {
  const int CELL = 10, ORG = (W - 46 * CELL) / 2;
  for (int j = 0; j < 46; j++) {
    for (int i = 0; i < 46; i++) {
      int cx = ORG + i * CELL + CELL / 2, cy = ORG + j * CELL + CELL / 2;
      float dx = cx - CX, dy = cy - CY;
      float d = sqrtf(dx * dx + dy * dy);
      if (d < 205 || d > 226) continue;
      float a = atan2f(dx, -dy) * 0.5f / PI;
      if (a < 0) a += 1.0f;
      bool lit = show && a <= frac;
      uint16_t c = P_TRACK;
      if (lit) c = override ? (uint16_t)override : leftColor(frac * 100.0f);
      cv->fillRect(cx - 4, cy - 4, 8, 8, c);
    }
  }
}

static void fmtRemain(uint32_t sec, char *out, size_t n) {
  uint32_t d = sec / 86400, h = (sec % 86400) / 3600, m = (sec % 3600) / 60;
  if (d) snprintf(out, n, "%ud %uh", (unsigned)d, (unsigned)h);
  else if (h) snprintf(out, n, "%uh %um", (unsigned)h, (unsigned)m);
  else snprintf(out, n, "%um", (unsigned)m);
}
static void remainOf(const Item &it, char *out, size_t n) {
  uint32_t el = (millis() - it.rxMs) / 1000;
  fmtRemain(it.resetIn > el ? it.resetIn - el : 0, out, n);
}
static void fullName(const Item &it, char *out, size_t n) {
  if (it.label[0]) snprintf(out, n, "%s %s", it.name, it.label);
  else snprintf(out, n, "%s", it.name);
}

static int page = 0;  // 0 = pet + dial, 1.. = usage bar pages
static int sel = 0;   // item shown on the home page
static bool pttHeld = false;
static void composePet();

// Chunky segmented bar: `segs` blocks, the first round(frac*segs) are lit.
static void segBar(int x, int y, int segs, int sw, int gap, int h, float used, uint16_t color) {
  int lit = used < 0 ? 0 : (int)(used * segs / 100.0f + 0.5f);
  if (used > 0 && lit == 0) lit = 1;
  for (int i = 0; i < segs; i++) cv->fillRect(x + i * (sw + gap), y, sw, h, i < lit ? color : P_TRACK);
}

// Pixel battery (4 blocks) + link square, centred on the row starting at `y`.
static void drawStatus(int y) {
  int bx = CX - 100;
  if (batPresent) {
    uint16_t bc = batCharging ? P_BLUE : batPct > 30 ? P_GREEN : batPct > 15 ? P_YELLOW : P_RED;
    cv->fillRect(bx, y, 30, 14, P_DIM);
    cv->fillRect(bx + 2, y + 2, 26, 10, P_TRACK);
    cv->fillRect(bx + 30, y + 4, 3, 6, P_DIM);
    int blocks = (batPct + 12) / 25;  // 0..4
    for (int i = 0; i < blocks && i < 4; i++) cv->fillRect(bx + 4 + i * 6, y + 4, 5, 6, bc);
    char t[12];
    snprintf(t, sizeof t, "%d%%", batPct);
    pt(t, bx + 40, y, 2, batCharging ? P_BLUE : P_DIM, 0);
  } else {
    pt(vbusIn ? "USB PWR" : "NO BATT", bx, y, 2, P_DIM, 0);
  }
  bool ok = linkFresh();
  cv->fillRect(CX + 22, y + 3, 8, 8, ok ? P_GREEN : P_RED);
  pt(!ok ? "no link" : dataSrc == 1 ? "USB" : "Wi-Fi", CX + 38, y, 2, P_DIM, 0);
}

static void drawHome(const Data &d) {
  if (d.n == 0) {
    drawDial(0, false);
    pt(d.ok ? "no limits" : "waiting for bridge", CX, 40, 2, P_DIM);
    drawStatus(412);
    return;
  }
  sel %= d.n;
  const Item &a = d.items[sel];
  bool na = a.used < 0;
  float left = leftOf(a);
  drawDial(na ? 0 : left / 100.0f, !na, pttHeld ? P_BLUE : 0);

  char nm[40], pc[12], rem[16], bot[32];
  fullName(a, nm, sizeof nm);
  if (na) snprintf(pc, sizeof pc, "--");
  else snprintf(pc, sizeof pc, "%d%%", (int)(left + 0.5f));
  pt(nm, CX, 32, 2, P_DIM);
  pt(pc, CX, 50, 4, na ? P_DIM : leftColor(left));
  if (na) snprintf(bot, sizeof bot, "unavailable");
  else { remainOf(a, rem, sizeof rem); snprintf(bot, sizeof bot, "resets in %s", rem); }
  pt(bot, CX, 392, 2, P_DIM);
  drawStatus(412);

  // pips: which limit is shown
  int n = d.n > 8 ? 8 : d.n, gap = 12, x0 = CX - (n - 1) * gap / 2;
  for (int i = 0; i < n; i++) cv->fillRect(x0 + i * gap - 3, 436, 6, 6, i == sel ? P_WHITE : P_TRACK);
}

static const int ROWS_PER_PAGE = 6;
static int pageCount(int n) { return n <= 0 ? 1 : (n + ROWS_PER_PAGE - 1) / ROWS_PER_PAGE; }

static void drawBars(const Data &d, int usagePage) {
  const int BX = 93, SEGS = 20, SW = 12, GAP = 2, BH = 14, BW = SEGS * (SW + GAP) - GAP;
  drawStatus(34);
  if (d.n == 0) { pt("no data", CX, CY - 7, 2, P_DIM); return; }
  int first = usagePage * ROWS_PER_PAGE;
  for (int r = 0; r < ROWS_PER_PAGE && first + r < d.n; r++) {
    const Item &it = d.items[first + r];
    int y = 76 + r * 54;
    bool na = it.used < 0;
    float left = leftOf(it);
    char nm[40], pc[12], rem[24];
    fullName(it, nm, sizeof nm);
    if (na) snprintf(pc, sizeof pc, "--");
    else snprintf(pc, sizeof pc, "%d%%", (int)(left + 0.5f));
    pt(nm, BX, y, 2, P_WHITE, 0);
    pt(pc, BX + BW, y, 2, na ? P_DIM : leftColor(left), 2);
    segBar(BX, y + 18, SEGS, SW, GAP, BH, left, leftColor(left));
    if (na) snprintf(rem, sizeof rem, "unavailable");
    else { char t[16]; remainOf(it, t, sizeof t); snprintf(rem, sizeof rem, "resets %s", t); }
    pt(rem, BX + BW, y + 36, 2, P_DIM, 2);
  }
  int pages = pageCount(d.n), gap = 12, x0 = CX - (pages - 1) * gap / 2;
  if (pages > 1) for (int i = 0; i < pages; i++) cv->fillRect(x0 + i * gap - 3, 436, 6, 6, i == usagePage ? P_WHITE : P_TRACK);
}

static void drawStatic() {
  Data d;
  portENTER_CRITICAL(&dataMux);
  d = data;
  portEXIT_CRITICAL(&dataMux);

  cv->fillScreen(C_BLACK);
  if (page == 0) drawHome(d);
  else drawBars(d, page - 1);

  // Flush the layer and the current pet frame together so the pet never blinks out.
  bool withPet = pet.ok && page == 0;
  if (withPet) {
    composePet();
    for (int y = 0; y < PET_RH; y++) {
      memcpy(petBg + y * PET_RW, bg + (PET_Y + y) * W + PET_X, PET_RW * 2);
      memcpy(bg + (PET_Y + y) * W + PET_X, petRect + y * PET_RW, PET_RW * 2);
    }
  }
  cv->flush();
  if (withPet) for (int y = 0; y < PET_RH; y++) memcpy(bg + (PET_Y + y) * W + PET_X, petBg + y * PET_RW, PET_RW * 2);
}

// ---------------------------------------------------------------- animation
static PetState baseState(const char *act) {
  if (!strcmp(act, "running")) return RUNNING;
  if (!strcmp(act, "waiting")) return WAITING;
  if (!strcmp(act, "review")) return REVIEW;
  if (!strcmp(act, "failed")) return FAILED;
  return IDLE;
}

static PetState curState = IDLE;
static int curFrame = 0;
static bool oneShot = false;
static uint32_t nextFrameMs = 0, nextIdleEventMs = 0;

// Touch-to-look: the 16 "look around" frames (rows 9-10) run clockwise from straight up, 22.5 deg apart.
static int lookIdx = -1;
static uint32_t lookUntilMs = 0;
static int lastLookDrawn = -1;
static void lookAt(int x, int y) {
  float dx = x - CX, dy = y - (CY - 50);  // aim from about head height
  float a = atan2f(dx, -dy) * 180.0f / PI;
  if (a < 0) a += 360.0f;
  lookIdx = (int)(a / 22.5f + 0.5f) % 16;
  lookUntilMs = millis() + 1200;
}

static void playOnce(PetState s) { curState = s; curFrame = 0; oneShot = true; nextFrameMs = 0; }

static void composePet() {
  const uint16_t *src = pet.start[curState] + (size_t)curFrame * pet.w * pet.h;
  for (int y = 0; y < PET_RH; y++) {
    memcpy(petRect + y * PET_RW, bg + (PET_Y + y) * W + PET_X, PET_RW * 2);
    const uint16_t *row = src + (y * 2 / 3) * pet.w;
    uint16_t *dst = petRect + y * PET_RW;
    for (int x = 0; x < PET_RW; x++) {
      uint16_t px = row[x * 2 / 3];
      if (px) dst[x] = px;
    }
  }
}

static void drawPetFrame() {
  if (!pet.ok || page != 0) return;
  composePet();
  gfx->draw16bitRGBBitmap(PET_X, PET_Y, petRect, PET_RW, PET_RH);
}

static void stepAnimation(uint32_t now, const char *act) {
  if (lookIdx >= 0) {
    if (now < lookUntilMs) {
      if (lookIdx != lastLookDrawn && pet.ok) {
        curState = lookIdx < 8 ? LOOK_R : LOOK_L;
        curFrame = lookIdx % 8;
        oneShot = false;
        lastLookDrawn = lookIdx;
        drawPetFrame();
      }
      return;
    }
    lookIdx = -1; lastLookDrawn = -1; curState = baseState(act); curFrame = 0; nextFrameMs = 0;
  }
  if (now < nextFrameMs) return;
  nextFrameMs = now + 120;
  drawPetFrame();
  if (!pet.ok) return;
  curFrame++;
  if (curFrame >= pet.frames[curState]) {
    curFrame = 0;
    if (oneShot) { oneShot = false; curState = baseState(act); }
  }
  if (!oneShot && curState != baseState(act)) { curState = baseState(act); curFrame = 0; }
  if (!oneShot && curState == IDLE && now > nextIdleEventMs) {
    nextIdleEventMs = now + 6000 + random(6000);
    playOnce(WAVE);
  }
}

// ---------------------------------------------------------------- input
static TouchDrvCST92xx touch;

// PWR button goes through the AXP2101 PMIC: poll its IRQ status for a short press.
static XPowersPMU pmu;
static bool pmuOk = false;

struct PwrEvents { bool any, shortPress; };
static PwrEvents pwrPoll() {
  PwrEvents e{false, false};
  if (!pmuOk) return e;
  pmu.getIrqStatus();
  bool pos = pmu.isPekeyPositiveIrq(), neg = pmu.isPekeyNegativeIrq();
  bool lng = pmu.isPekeyLongPressIrq();
  e.shortPress = pmu.isPekeyShortPressIrq();
  e.any = pos || neg || lng || e.shortPress;
  if (e.any) {
    Serial.printf("pwr irq: pos=%d neg=%d short=%d long=%d\n", pos, neg, e.shortPress, lng);
    pmu.clearIrqStatus();
  }
  return e;
}

// ---------------------------------------------------------------- power / sleep
enum Power { AWAKE, DIMMED, SLEEP };
static Power power = AWAKE;
static uint32_t lastActiveMs = 0;
static const uint32_t DIM_AFTER_MS = 30000, OFF_AFTER_MS = 60000;
static const uint8_t BRIGHT = 130, BRIGHT_DIM = 20;

static void setPower(Power p) {
  if (p == power) return;
  if (power == SLEEP) gfx->displayOn();
  power = p;
  if (p == AWAKE) gfx->setBrightness(BRIGHT);
  else if (p == DIMMED) gfx->setBrightness(BRIGHT_DIM);
  else gfx->displayOff();
}
static void wake() { lastActiveMs = millis(); setPower(AWAKE); }

// ---------------------------------------------------------------- wifi poller
#ifdef HAVE_WIFI
static void wifiTask(void *) {
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  for (;;) {
    if (WiFi.status() == WL_CONNECTED) {
      HTTPClient http;
      http.setTimeout(5000);
      if (http.begin(BRIDGE_URL) && http.GET() == 200) applyJson(http.getString().c_str(), 2);
      http.end();
    }
    vTaskDelay(pdMS_TO_TICKS(10000));
  }
}
#endif

// ---------------------------------------------------------------- main
void setup() {
  Serial.setRxBufferSize(8192);  // JSON lines arrive while a frame is being drawn
  Serial.begin(115200);
  pinMode(BOOT_PIN, INPUT_PULLUP);
  Wire.begin(IIC_SDA, IIC_SCL);
  Wire.setClock(400000);
  pmuOk = pmu.begin(Wire, AXP2101_SLAVE_ADDRESS, IIC_SDA, IIC_SCL);
  if (pmuOk) {
    pmu.disableIRQ(XPOWERS_AXP2101_ALL_IRQ);
    pmu.enableBattVoltageMeasure();
    pmu.enableVbusVoltageMeasure();
    pmu.clearIrqStatus();
    pmu.enableIRQ(XPOWERS_AXP2101_PKEY_SHORT_IRQ | XPOWERS_AXP2101_PKEY_LONG_IRQ | XPOWERS_AXP2101_PKEY_POSITIVE_IRQ | XPOWERS_AXP2101_PKEY_NEGATIVE_IRQ);
  } else Serial.println("PMU not found");

  Serial.print("i2c devices:");
  for (uint8_t a = 8; a < 120; a++) {
    Wire.beginTransmission(a);
    if (Wire.endTransmission() == 0) Serial.printf(" 0x%02X", a);
  }
  Serial.println();
  if (!gfx->begin()) Serial.println("gfx begin failed");
  gfx->setBrightness(BRIGHT);
  cv = new Arduino_Canvas(W, H, gfx, 0, 0);
  cv->begin(GFX_SKIP_OUTPUT_BEGIN);
  bg = cv->getFramebuffer();
  petRect = (uint16_t *)ps_malloc(PET_RW * PET_RH * 2);
  petBg = (uint16_t *)ps_malloc(PET_RW * PET_RH * 2);

  touch.setPins(TP_RESET, TP_INT);
  if (!touch.begin(Wire, CST92XX_SLAVE_ADDRESS, IIC_SDA, IIC_SCL)) Serial.println("touch init failed");
  touch.setMaxCoordinates(W, H);
  touch.setMirrorXY(true, true);

  pet.ok = petInit();
  Serial.printf("pet: %s\n", pet.ok ? "ok" : "missing (flash firmware/data/pet.bin to the 'pet' partition)");
  if (!pet.ok) {
    cv->fillScreen(C_BLACK);
    pt("pet.bin not flashed", CX, CY - 7, 2, P_YELLOW);
    cv->flush();
  }
  lastActiveMs = millis();
  drawStatic();
#ifdef HAVE_WIFI
  xTaskCreatePinnedToCore(wifiTask, "wifi", 8192, nullptr, 1, nullptr, 0);
#endif
}

void loop() {
  static uint32_t lastVersion = ~0u, lastStaticMs = 0, lastTouchMs = 0, bootDownMs = 0;
  static bool touchDown = false, bootDown = false;
  static String line;
  uint32_t now = millis();

  // USB serial feed (dev mode): one JSON object per line.
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n') {
      if (line.length() && line[0] == '{') applyJson(line.c_str(), 1);
      line = "";
    } else if (line.length() < 4096) line += c;
  }

  // Touch: first contact wakes. Awake: ring = next limit, pet = jump, elsewhere = pet looks there.
  static int16_t tx[1], ty[1];
  static int zone = 0;  // 0 look, 1 ring, 2 pet
  bool touching = false;
  if (now - lastTouchMs > 20) {
    lastTouchMs = now;
    touching = touch.getPoint(tx, ty, 1) > 0;
  } else touching = touchDown;  // between polls keep the previous state
  if (touching && now - lastTouchMs == 0) {
    if (!touchDown) {
      touchDown = true;
      bool wasAwake = (power == AWAKE);
      wake();
      zone = -1;
      if (wasAwake && page == 0) {
        float dx = tx[0] - CX, dy = ty[0] - CY;
        if (dx * dx + dy * dy > 190.0f * 190.0f) { zone = 1; sel++; lastStaticMs = 0; }
        else if (fabsf(dx) < 75 && fabsf(dy) < 125) { zone = 2; playOnce(JUMP); }
        else zone = 0;
      }
    }
    lastActiveMs = now;
    if (zone == 0) lookAt(tx[0], ty[0]);
  } else if (!touching) touchDown = false;

  // BOOT button: short = switch page, hold = push-to-talk (voice capture is a TODO).
  bool boot = digitalRead(BOOT_PIN) == LOW;
  if (boot && !bootDown) { bootDown = true; bootDownMs = now; }
  if (boot && bootDown && !pttHeld && now - bootDownMs > 600) { pttHeld = true; wake(); lastStaticMs = 0; Serial.println("ptt: start"); }
  if (!boot && bootDown) {
    bootDown = false;
    if (pttHeld) { pttHeld = false; Serial.println("ptt: end"); }
    else {
      bool wasAwake = (power == AWAKE);
      wake();
      if (wasAwake) { Data tmp; portENTER_CRITICAL(&dataMux); tmp.n = data.n; portEXIT_CRITICAL(&dataMux); page = (page + 1) % (1 + pageCount(tmp.n)); }
    }
    lastStaticMs = 0;
  }

  // PWR button: press while asleep wakes at once; a short press while awake sleeps.
  // (A ~6 s hold still powers off via the PMIC.)
  static uint32_t lastPwrPollMs = 0, pwrWokeMs = 0;
  if (now - lastPwrPollMs > 40) {
    lastPwrPollMs = now;
    PwrEvents e = pwrPoll();
    if (power == SLEEP) {
      if (e.any) { wake(); pwrWokeMs = now; lastStaticMs = 0; }
    } else if (e.shortPress && now - pwrWokeMs > 1500) {
      setPower(SLEEP);
    }
  }

  // Battery and link status (cheap I2C reads every 5 s; redraw only when something shown changed).
  static uint32_t lastBatMs = 0;
  if (pmuOk && (lastBatMs == 0 || now - lastBatMs > 5000)) {
    lastBatMs = now ? now : 1;
    batPresent = pmu.isBatteryConnect();
    batPct = batPresent ? pmu.getBatteryPercent() : 0;
    batCharging = pmu.isCharging();
    vbusIn = pmu.isVbusIn();
  }
  uint32_t key = (batPresent << 0) | (batCharging << 1) | (vbusIn << 2) | (linkFresh() << 3) | ((uint32_t)dataSrc << 4) | ((uint32_t)(batPct & 0x7F) << 8);
  if (key != statusKey) { statusKey = key; lastStaticMs = 0; }

  // Idle dimming / screen off.
  if (power == AWAKE && (int32_t)(now - lastActiveMs) > (int32_t)DIM_AFTER_MS) setPower(DIMMED);
  if (power == DIMMED && (int32_t)(now - lastActiveMs) > (int32_t)OFF_AFTER_MS) setPower(SLEEP);

  // Data / activity changes.
  char act[12];
  portENTER_CRITICAL(&dataMux);
  strlcpy(act, data.activity, sizeof act);
  portEXIT_CRITICAL(&dataMux);
  static char lastAct[12] = "idle";
  if (strcmp(act, lastAct)) {
    if (!strcmp(act, "waiting")) wake();  // approval needed: light up
    if (!strcmp(act, "done")) { wake(); playOnce(JUMP); }
    strlcpy(lastAct, act, sizeof lastAct);
  }

  if (power == SLEEP) { delay(30); return; }

  if (dataVersion != lastVersion || now - lastStaticMs > 60000 || lastStaticMs == 0) {
    lastVersion = dataVersion;
    lastStaticMs = now ? now : 1;
    drawStatic();
  }
  stepAnimation(now, act);
  delay(5);
}
