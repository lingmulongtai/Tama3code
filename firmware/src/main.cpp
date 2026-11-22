// tamacode: Codex-pet desk companion for the Waveshare ESP32-S3-Touch-AMOLED-1.75.
// Shows AI usage limits (fed by the Mac-side bridge) as rings around an animated pet.
#include <Arduino.h>
#include <ArduinoJson.h>
#include <Wire.h>
#include <esp_partition.h>

#include <U8g2lib.h>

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
  char name[16];
  char label[12];
  float used;
  uint32_t resetIn;  // seconds, at receive time
  uint32_t rxMs;
};
struct Data {
  Item items[8];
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
      if (d.n >= 8) break;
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
static uint16_t usageColor(float used) { return used < 60 ? C_GREEN : used < 85 ? C_YELLOW : C_RED; }
static uint16_t rgb(uint8_t r, uint8_t g, uint8_t b) { return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3); }

// Text with a u8g2 font; x is the anchor (align 0 left, 1 center, 2 right), y the baseline.
static void txt(const char *s, int x, int y, const uint8_t *font, uint16_t color, int align = 1) {
  int16_t x1, y1;
  uint16_t tw, th;
  cv->setFont(font);
  cv->setTextColor(color);
  cv->getTextBounds(s, 0, 0, &x1, &y1, &tw, &th);
  int px = align == 1 ? x - (int)tw / 2 : align == 2 ? x - (int)tw : x;
  cv->setCursor(px - x1, y);
  cv->print(s);
}

// Watch-dial gauge: 90 ticks starting at 12 o'clock, running clockwise.
// Lit ticks take their colour from their position on the dial (green -> amber -> red).
static const int DIAL_TICKS = 90;
static void drawDial(float frac, bool show, int override = 0) {
  const int r1 = 228, r2 = 212;
  const float slot = 360.0f / DIAL_TICKS;
  for (int y = CY - r1; y <= CY + r1; y++) {
    if (y < 0 || y >= H) continue;
    for (int x = CX - r1; x <= CX + r1; x++) {
      if (x < 0 || x >= W) continue;
      float dx = x - CX + 0.5f, dy = y - CY + 0.5f;
      float d2 = dx * dx + dy * dy;
      if (d2 > (float)r1 * r1 || d2 < (float)r2 * r2) continue;
      float a = atan2f(dx, -dy) * 180.0f / PI;
      if (a < 0) a += 360.0f;
      float in = fmodf(a + slot * 0.3f, slot);       // tick is the first 60% of each slot
      if (in > slot * 0.6f) continue;
      int idx = (int)((a + slot * 0.3f) / slot) % DIAL_TICKS;
      bool lit = show && (idx + 0.5f) / DIAL_TICKS <= frac;
      uint16_t c = C_TRACK;
      if (lit) c = override ? (uint16_t)override : usageColor((idx + 0.5f) * 100.0f / DIAL_TICKS);
      bg[y * W + x] = c;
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

static int page = 0;  // 0 = pet + dial, 1 = usage bars
static int sel = 0;   // item shown on the home page
static bool pttHeld = false;
static void composePet();

// Status line centred on `cy`: battery (icon + %) on the left, link state on the right.
static void drawStatus(int cy) {
  int bx = CX - 96;
  uint16_t bc = batPct > 30 ? C_GREEN : batPct > 15 ? C_YELLOW : C_RED;
  if (batCharging) bc = C_BLUE;
  if (batPresent) {
    cv->drawRoundRect(bx, cy - 6, 24, 12, 3, C_DIM);
    cv->fillRect(bx + 24, cy - 3, 2, 6, C_DIM);
    int w = (20 * batPct) / 100;
    if (w > 0) cv->fillRoundRect(bx + 2, cy - 4, w, 8, 2, bc);
    char t[12];
    snprintf(t, sizeof t, "%d%%%s", batPct, batCharging ? "+" : "");
    txt(t, bx + 32, cy + 5, u8g2_font_helvR10_tf, C_DIM, 0);
  } else {
    txt(vbusIn ? "USB power" : "no battery", bx, cy + 5, u8g2_font_helvR10_tf, C_DIM, 0);
  }
  bool ok = linkFresh();
  const char *lbl = !ok ? "no link" : dataSrc == 1 ? "USB" : "Wi-Fi";
  cv->fillCircle(CX + 30, cy, 4, ok ? C_GREEN : C_RED);
  txt(lbl, CX + 40, cy + 5, u8g2_font_helvR10_tf, C_DIM, 0);
}

static void drawHome(const Data &d) {
  if (d.n == 0) {
    drawDial(0, false);
    txt(d.ok ? "no limits" : "waiting for bridge", CX, 58, u8g2_font_helvB14_tf, C_DIM);
    drawStatus(437);
    return;
  }
  sel %= d.n;
  const Item &a = d.items[sel];
  bool na = a.used < 0;
  drawDial(na ? 0 : a.used / 100.0f, !na, pttHeld ? C_BLUE : 0);

  char nm[40], pc[12], rem[16], bot[32];
  fullName(a, nm, sizeof nm);
  if (na) snprintf(pc, sizeof pc, "--");
  else snprintf(pc, sizeof pc, "%d%%", (int)(a.used + 0.5f));
  txt(nm, CX, 40, u8g2_font_helvB12_tf, C_DIM);
  txt(pc, CX, 70, u8g2_font_helvB24_tf, na ? C_DIM : usageColor(a.used));
  if (na) snprintf(bot, sizeof bot, "unavailable");
  else { remainOf(a, rem, sizeof rem); snprintf(bot, sizeof bot, "resets in %s", rem); }
  txt(bot, CX, 407, u8g2_font_helvR12_tf, C_DIM);

  // page dots: which limit is shown
  int n = d.n > 8 ? 8 : d.n, gap = 16, x0 = CX - (n - 1) * gap / 2;
  for (int i = 0; i < n; i++) cv->fillCircle(x0 + i * gap, 420, i == sel ? 4 : 2, i == sel ? C_WHITE : C_TRACK);
  drawStatus(437);
}

static void drawBars(const Data &d) {
  const int BX = 96, BW = 274, BH = 10;
  drawStatus(50);
  if (d.n == 0) { txt("no data", CX, CY, u8g2_font_helvB14_tf, C_DIM); return; }
  for (int i = 0; i < d.n && i < 6; i++) {
    const Item &it = d.items[i];
    int y = 100 + i * 54;  // baseline of the first line
    bool na = it.used < 0;
    char nm[40], pc[12], rem[16];
    fullName(it, nm, sizeof nm);
    if (na) snprintf(pc, sizeof pc, "--");
    else snprintf(pc, sizeof pc, "%d%%", (int)(it.used + 0.5f));
    txt(nm, BX, y, u8g2_font_helvB12_tf, C_WHITE, 0);
    txt(pc, BX + BW, y, u8g2_font_helvB12_tf, na ? C_DIM : usageColor(it.used), 2);
    cv->fillRoundRect(BX, y + 8, BW, BH, BH / 2, C_TRACK);
    if (!na) {
      int w = (int)(BW * (it.used > 100 ? 100 : it.used) / 100.0f);
      if (w < BH && it.used > 0) w = BH;
      if (w > 0) cv->fillRoundRect(BX, y + 8, w, BH, BH / 2, usageColor(it.used));
    }
    if (na) snprintf(rem, sizeof rem, "unavailable");
    else { char t[16]; remainOf(it, t, sizeof t); snprintf(rem, sizeof rem, "resets %s", t); }
    txt(rem, BX + BW, y + 30, u8g2_font_helvR10_tf, C_DIM, 2);
  }
}

static void drawStatic() {
  Data d;
  portENTER_CRITICAL(&dataMux);
  d = data;
  portEXIT_CRITICAL(&dataMux);

  cv->fillScreen(C_BLACK);
  if (page == 0) drawHome(d);
  else drawBars(d);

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
static const uint8_t BRIGHT = 160, BRIGHT_DIM = 20;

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
    txt("pet.bin not flashed", CX, CY, u8g2_font_helvB14_tf, C_YELLOW);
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
    else { wake(); page = !page; }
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
  if (power == AWAKE && now - lastActiveMs > DIM_AFTER_MS) setPower(DIMMED);
  if (power == DIMMED && now - lastActiveMs > OFF_AFTER_MS) setPower(SLEEP);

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
