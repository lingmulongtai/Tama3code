// tamacode: Codex-pet desk companion for the Waveshare ESP32-S3-Touch-AMOLED-1.75.
// Shows AI usage limits (fed by the Mac-side bridge) as rings around an animated pet.
#include <Arduino.h>
#include <ArduinoJson.h>
#include <Wire.h>
#include <esp_partition.h>
#include "miniz.h"  // the ROM's inflate (pet frames)

#include "Arduino_GFX_Library.h"
#include "TouchDrvCSTXXX.hpp"
#define XPOWERS_CHIP_AXP2101
#include "XPowersLib.h"
#include "mic.h"
#include "pin_config.h"

#include <HTTPClient.h>
#include <U8g2lib.h>
#include <Preferences.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <WiFi.h>
#include "esp_core_dump.h"
#include "esp_sleep.h"
#include "esp_wifi.h"
#include "qrcode.h"  // esp_qrcode (bundled with the core)
#include "driver/gpio.h"

#if __has_include("secrets.h")
#include "secrets.h"  // optional first-boot Wi-Fi defaults (gitignored)
#endif

// The UI keeps a few KB of state on the stack (Data snapshots); the default 8 KB loop stack overflowed.
SET_LOOP_TASK_STACK_SIZE(24 * 1024);

// ---------------------------------------------------------------- display
static Arduino_DataBus *bus = new Arduino_ESP32QSPI(LCD_CS, LCD_SCLK, LCD_SDIO0, LCD_SDIO1, LCD_SDIO2, LCD_SDIO3);
static Arduino_CO5300 *gfx = new Arduino_CO5300(bus, LCD_RESET, 0, LCD_WIDTH, LCD_HEIGHT, 6, 0, 0, 0);
static Arduino_Canvas *cv;  // static layer (rings + text); the pet is blitted over it
static uint16_t *bg;        // == cv framebuffer

static const int W = LCD_WIDTH, H = LCD_HEIGHT, CX = W / 2, CY = H / 2;
// The pet's screen rectangle, inside the gauge ring. Only the part of the 192x208 cell a pet actually
// draws in (its bounding box, from the pack) is shown: scaled to fit, at most 3/2, and centred.
static const int PET_RW = 260, PET_RH = 300;
// The CO5300 takes windows that start on an even column/row and span an even count: keep both even.
static const int PET_X = (CX - PET_RW / 2) & ~1, PET_Y = (CY - PET_RH / 2) & ~1;
static int16_t petCol[PET_RW], petRow[PET_RH];  // source column / row for each screen one, -1 = empty
// petStrip: a few rows of the pet, composed and pushed in turn (internal RAM, so composing stays fast;
// a whole pet frame there took 126 KB and left Wi-Fi too little to run HTTP requests).
static const int PET_STRIP = 24;
static uint16_t *petStrip, *petBg;

static const uint16_t C_BLACK = 0x0000, C_WHITE = 0xFFFF, C_TRACK = 0x2104, C_DIM = 0x8410;
static const uint16_t C_GREEN = 0x07E0, C_YELLOW = 0xFFE0, C_RED = 0xF800, C_BLUE = 0x041F;

// ---------------------------------------------------------------- battery + link status
static volatile uint32_t lastDataMs = 0;
static volatile uint8_t dataSrc = 0;  // 1 = USB serial, 2 = Wi-Fi
static bool batPresent = false, batCharging = false, vbusIn = false;
static int batPct = 0;

static bool linkFresh() { return lastDataMs && millis() - lastDataMs < 15000; }

// ---------------------------------------------------------------- pet blob
enum PetState : uint8_t { IDLE, RUN_R, RUN_L, WAVE, JUMP, FAILED, WAITING, RUNNING, REVIEW, LOOK_R, LOOK_L, N_STATES };

// The pet partition holds a pack of pets (tools/convert_pet.py): each frame is a zlib stream of 192x208
// RGB565 pixels, inflated with the ROM's miniz into a PSRAM buffer when the shown frame changes.
struct Pet {
  bool ok = false;
  uint16_t w = 0, h = 0, n = 0;
  uint16_t frames[16] = {};
  uint16_t first[16] = {};  // index of each state's first frame
  uint16_t box[4] = {};     // drawn area of the cell: x, y, w, h
  const uint8_t *block = nullptr;
  const uint32_t *offs = nullptr;  // frame i is block[offs[i] .. offs[i + 1])
  char name[24] = "";
} pet;
static const uint8_t *petPack = nullptr;
static uint16_t petCount = 0;
static uint16_t *petFrameBuf = nullptr;
static tinfl_decompressor *petInfl = nullptr;
static int petCached = -1;  // frame index held in petFrameBuf

static bool petSelect(int i) {
  pet.ok = false;
  petCached = -1;
  if (!petPack || i < 0 || i >= petCount || !petFrameBuf || !petInfl) return false;
  uint32_t bo;
  memcpy(&bo, petPack + 8 + 4 * i, 4);
  const uint8_t *b = petPack + bo;
  memcpy(pet.name, b, 24);
  pet.name[23] = 0;
  memcpy(&pet.w, b + 24, 2);
  memcpy(&pet.h, b + 26, 2);
  memcpy(&pet.n, b + 28, 2);
  memcpy(pet.box, b + 30, 8);
  if (pet.n == 0 || pet.n > 16 || pet.w != 192 || pet.h != 208) return false;
  if (!pet.box[2] || !pet.box[3] || pet.box[0] + pet.box[2] > pet.w || pet.box[1] + pet.box[3] > pet.h) return false;
  memset(pet.frames, 0, sizeof pet.frames);
  int total = 0;
  for (int k = 0; k < pet.n; k++) {
    memcpy(&pet.frames[k], b + 38 + 2 * k, 2);
    pet.first[k] = total;
    total += pet.frames[k];
  }
  pet.block = b;
  pet.offs = (const uint32_t *)(b + ((38 + 2 * pet.n + 3) & ~3));
  // Scale (x256) so the drawn area fits the rectangle, never above 3/2; nearest-neighbour maps.
  int sc = min(384, min(PET_RW * 256 / pet.box[2], PET_RH * 256 / pet.box[3]));
  int dw = pet.box[2] * sc / 256, dh = pet.box[3] * sc / 256;
  int ox = (PET_RW - dw) / 2, oy = (PET_RH - dh) / 2;
  for (int x = 0; x < PET_RW; x++) petCol[x] = x >= ox && x < ox + dw ? pet.box[0] + (x - ox) * 256 / sc : -1;
  for (int y = 0; y < PET_RH; y++) petRow[y] = y >= oy && y < oy + dh ? pet.box[1] + (y - oy) * 256 / sc : -1;
  return pet.ok = pet.frames[0] > 0;
}

static bool petInit(int which) {
  const esp_partition_t *p = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x40, "pet");
  if (!p) return false;
  const void *ptr = nullptr;
  esp_partition_mmap_handle_t handle;
  if (esp_partition_mmap(p, 0, p->size, ESP_PARTITION_MMAP_DATA, &ptr, &handle) != ESP_OK) return false;
  const uint8_t *b = (const uint8_t *)ptr;
  if (memcmp(b, "PETP", 4) != 0) return false;
  memcpy(&petCount, b + 6, 2);
  petPack = b;
  petFrameBuf = (uint16_t *)ps_malloc(192 * 208 * 2);
  // internal RAM: inflating with its tables in PSRAM is several times slower
  petInfl = (tinfl_decompressor *)heap_caps_malloc(sizeof(tinfl_decompressor), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  return petSelect(which < petCount ? which : 0) || petSelect(0);
}

// Pixels of one frame. A state the pet doesn't have (older atlases lack the look rows) shows idle.
static const uint16_t *petFrame(int state, int frame) {
  if (state >= pet.n || !pet.frames[state]) state = IDLE;
  int idx = pet.first[state] + frame % pet.frames[state];
  if (idx != petCached) {
    size_t inLen = pet.offs[idx + 1] - pet.offs[idx], outLen = (size_t)pet.w * pet.h * 2;
    tinfl_init(petInfl);
    tinfl_status st = tinfl_decompress(petInfl, pet.block + pet.offs[idx], &inLen, (uint8_t *)petFrameBuf, (uint8_t *)petFrameBuf,
                                       &outLen, TINFL_FLAG_PARSE_ZLIB_HEADER | TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
    if (st != TINFL_STATUS_DONE) memset(petFrameBuf, 0, (size_t)pet.w * pet.h * 2);
    petCached = idx;
  }
  return petFrameBuf;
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
  uint32_t vid = 0;  // voice session id from the bridge (0 = none)
  char vst[12] = "";
  char vtext[1536] = "";
  char vto[64] = "";
  char verr[64] = "";
  uint8_t vrun = 0;  // the chosen chat is working right now (steer / queue choice)
  struct Thr { char id[64]; char title[112]; uint8_t run; } thr[8];
  uint8_t nThr = 0;
  char target[64] = "latest";  // chosen chat id on the bridge, or "latest"
  struct Pr { char repo[24]; uint16_t num; char title[184]; char chk[8]; uint8_t conflict, review; } prs[8];
  uint8_t nPr = 0;
};

// One chat's recent messages (fetched on demand for the detail view).
struct Detail {
  char id[64] = "";
  char title[184] = "";
  char st[16] = "";
  char err[64] = "";
  uint8_t n = 0;
  uint8_t user[12];     // 1 = written by the user
  uint16_t off[12];     // message i starts at text + off[i]
  char text[4608] = "";
};
static Detail det;
static volatile uint32_t detVersion = 0;

// strlcpy that never cuts a UTF-8 character in half (a torn byte renders as garbage).
static void u8cpy(char *dst, const char *src, size_t cap) {
  size_t n = strlen(src);
  if (n >= cap) {
    n = cap - 1;
    while (n > 0 && ((uint8_t)src[n] & 0xC0) == 0x80) n--;
  }
  memcpy(dst, src, n);
  dst[n] = 0;
}
static Data data;
static portMUX_TYPE dataMux = portMUX_INITIALIZER_UNLOCKED;
static volatile uint32_t dataVersion = 0;

static void applyDetail(JsonObject o) {
  Detail *t = new Detail;
  u8cpy(t->id, o["id"] | "", sizeof t->id);
  u8cpy(t->title, o["t"] | "", sizeof t->title);
  u8cpy(t->st, o["st"] | "", sizeof t->st);
  u8cpy(t->err, o["err"] | "", sizeof t->err);
  size_t used = 0;
  for (JsonArray m : o["m"].as<JsonArray>()) {
    if (t->n >= 12) break;
    const char *x = m[1] | "";
    size_t room = sizeof t->text - used;
    if (room < 8) break;
    t->user[t->n] = !strcmp(m[0] | "", "u");
    t->off[t->n] = used;
    u8cpy(t->text + used, x, room);
    used += strlen(t->text + used) + 1;
    t->n++;
  }
  portENTER_CRITICAL(&dataMux);
  det = *t;
  detVersion++;
  portEXIT_CRITICAL(&dataMux);
  delete t;
}

// Runs on the loop (USB) and on Wi-Fi tasks with small stacks: the big structs live on the heap.
static void applyJson(const char *json, uint8_t src) {
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, json);
  if (err) return;
  if (doc["detail"].is<JsonObject>()) applyDetail(doc["detail"]);
  if (!doc["providers"].is<JsonArray>() && !doc["voice"] && !doc["threads"].is<JsonArray>()) return;
  Data *dp = new Data;
  Data &d = *dp;
  if (!doc["providers"].is<JsonArray>()) {  // e.g. a voice-only reply: keep what we have
    portENTER_CRITICAL(&dataMux);
    d = data;
    portEXIT_CRITICAL(&dataMux);
  } else {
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
    lastDataMs = millis();
    dataSrc = src;
  }
  if (doc["threads"].is<JsonArray>()) {
    d.nThr = 0;
    for (JsonObject t : doc["threads"].as<JsonArray>()) {
      if (d.nThr >= 8) break;
      strlcpy(d.thr[d.nThr].id, t["id"] | "", sizeof d.thr[0].id);
      u8cpy(d.thr[d.nThr].title, t["t"] | "", sizeof d.thr[0].title);
      d.thr[d.nThr].run = t["r"] | 0;
      d.nThr++;
    }
    strlcpy(d.target, doc["target"] | "latest", sizeof d.target);
  }
  if (doc["prs"].is<JsonArray>()) {
    d.nPr = 0;
    for (JsonObject p : doc["prs"].as<JsonArray>()) {
      if (d.nPr >= 8) break;
      Data::Pr &q = d.prs[d.nPr++];
      u8cpy(q.repo, p["r"] | "", sizeof q.repo);
      q.num = p["n"] | 0;
      u8cpy(q.title, p["t"] | "", sizeof q.title);
      u8cpy(q.chk, p["c"] | "", sizeof q.chk);
      q.conflict = p["m"] | 0;
      q.review = p["rv"] | 0;
    }
  }
  JsonObject v = doc["voice"];
  if (v) {
    d.vid = v["id"] | 0;
    strlcpy(d.vst, v["st"] | "", sizeof d.vst);
    u8cpy(d.vtext, v["text"] | "", sizeof d.vtext);
    u8cpy(d.vto, v["to"] | "", sizeof d.vto);
    strlcpy(d.verr, v["err"] | "", sizeof d.verr);
    d.vrun = v["run"] | 0;
  }
  portENTER_CRITICAL(&dataMux);
  data = d;
  dataVersion++;
  portEXIT_CRITICAL(&dataMux);
  delete dp;
}

// ---------------------------------------------------------------- settings (NVS)
// Saved Wi-Fi networks, most recently used first. The device joins the strongest one in range.
struct WifiNet { String ssid, pass, url; };
static const int MAX_NETS = 5;
struct Settings {
  String ssid, pass, url;  // the network in use (or being tried); url is the bridge for it
  WifiNet nets[MAX_NETS];
  int nNets = 0;
  uint8_t bright = 1;  // index into BRIGHTS
  uint8_t sleep = 2;   // index into SLEEP_S (screen-off time), default 15 s
  bool voiceAuto = false;  // false: recognised text waits for approval; true: sends after a countdown
  uint8_t pet = 0;         // which pet of the pack
};
static Settings cfg;
static SemaphoreHandle_t cfgMtx;
static Preferences prefs;
static const uint8_t BRIGHTS[] = {60, 130, 220};
static const char *BRIGHT_NAMES[] = {"low", "mid", "high"};
static const uint16_t SLEEP_S[] = {5, 10, 15, 30, 60, 120, 300, 0};  // 0 = never
static const char *SLEEP_NAMES[] = {"5s", "10s", "15s", "30s", "1m", "2m", "5m", "never"};
static const int N_SLEEP = sizeof(SLEEP_S) / sizeof(SLEEP_S[0]);
static volatile bool wifiReconf = true;

static void loadCfg() {
  prefs.begin("tamacode", true);
  cfg.nNets = min((int)prefs.getUChar("nnet", 0), MAX_NETS);
  for (int i = 0; i < cfg.nNets; i++) {
    char k[8];
    snprintf(k, sizeof k, "n%ds", i); cfg.nets[i].ssid = prefs.getString(k, "");
    snprintf(k, sizeof k, "n%dp", i); cfg.nets[i].pass = prefs.getString(k, "");
    snprintf(k, sizeof k, "n%du", i); cfg.nets[i].url = prefs.getString(k, "");
  }
  if (!prefs.isKey("nnet") && prefs.getString("ssid", "").length())  // single network saved by older firmware
    cfg.nets[cfg.nNets++] = {prefs.getString("ssid", ""), prefs.getString("pass", ""), prefs.getString("url", "")};
  cfg.bright = prefs.getUChar("bri", 1);
  cfg.sleep = prefs.getUChar("slp2", 2);
  cfg.voiceAuto = prefs.getBool("vauto", false);
  cfg.pet = prefs.getUChar("pet", 0);
  prefs.end();
#ifdef WIFI_SSID
  if (!cfg.nNets) cfg.nets[cfg.nNets++] = {WIFI_SSID, WIFI_PASS, BRIDGE_URL};
#endif
  if (cfg.nNets) { cfg.ssid = cfg.nets[0].ssid; cfg.pass = cfg.nets[0].pass; cfg.url = cfg.nets[0].url; }
  if (cfg.bright >= 3) cfg.bright = 1;
  if (cfg.sleep >= N_SLEEP) cfg.sleep = 2;
}
static void saveCfg() {
  xSemaphoreTake(cfgMtx, portMAX_DELAY);
  prefs.begin("tamacode", false);
  if (prefs.isKey("ssid")) { prefs.remove("ssid"); prefs.remove("pass"); prefs.remove("url"); }
  for (int i = 0; i < MAX_NETS; i++) {
    char k[8];
    const char *suf = "spu";
    for (int f = 0; f < 3; f++) {
      snprintf(k, sizeof k, "n%d%c", i, suf[f]);
      if (i < cfg.nNets) prefs.putString(k, f == 0 ? cfg.nets[i].ssid : f == 1 ? cfg.nets[i].pass : cfg.nets[i].url);
      else if (prefs.isKey(k)) prefs.remove(k);
    }
  }
  prefs.putUChar("nnet", cfg.nNets);
  prefs.putUChar("bri", cfg.bright);
  prefs.putUChar("slp2", cfg.sleep);
  prefs.putBool("vauto", cfg.voiceAuto);
  prefs.putUChar("pet", cfg.pet);
  prefs.end();
  xSemaphoreGive(cfgMtx);
}
// Call with cfgMtx held.
static int findNet(const String &ssid) {
  for (int i = 0; i < cfg.nNets; i++) if (cfg.nets[i].ssid == ssid) return i;
  return -1;
}
// Makes net i the one in use. A network saved without a bridge URL borrows another network's.
static void useNet(int i) {
  cfg.ssid = cfg.nets[i].ssid;
  cfg.pass = cfg.nets[i].pass;
  cfg.url = cfg.nets[i].url;
  for (int j = 0; j < cfg.nNets && cfg.url.isEmpty(); j++) cfg.url = cfg.nets[j].url;
}
// Moves net i to the front (most recently used).
static void netToFront(int i) {
  WifiNet n = cfg.nets[i];
  for (; i > 0; i--) cfg.nets[i] = cfg.nets[i - 1];
  cfg.nets[0] = n;
}
static void removeNet(int i) {
  for (; i < cfg.nNets - 1; i++) cfg.nets[i] = cfg.nets[i + 1];
  cfg.nets[--cfg.nNets] = WifiNet();
}

// ---------------------------------------------------------------- screens
enum Screen { HOME, BARS, SETTINGS, SETUP, VOICE, THREADS, TLIST, DETAIL, PRS };  // TLIST/DETAIL: chats, PRS: pull requests
static Screen threadsReturn = SETTINGS;  // where the chat picker returns to
static int thrScroll = 0;
static Screen screen = HOME;
static int usagePage = 0;  // which page of usage bars
static int sel = 0;        // item shown on the home page
static bool pttHeld = false;
static float holdFrac = -1;  // PWR hold progress (0..1) toward opening settings, -1 = not holding
static bool dirty = true;  // static layer needs redrawing
// A finger-driven page slide in progress (see beginSlide).
static struct {
  bool on = false, settling = false, commit = false;
  uint8_t axis = 0;  // 0 horizontal, 1 vertical
  int8_t sign = 1;   // direction the pages move in
  Screen from = HOME, to = HOME;
  float t = 0, v = 0;  // progress 0..1 and its speed (per second)
  int shownPx = -1;
  uint32_t lastMs = 0;
} slide;
// Pages in the panel's byte order (PSRAM). pageA always mirrors what the panel shows (kept up to date
// by every flush), so a slide only has to render the page it pulls in, into pageB.
static uint16_t *pageA = nullptr, *pageB = nullptr;
static int16_t rowX0[466], rowX1[466];  // the part of each row inside the round glass (even-aligned)
static void initRows() {
  const int R2 = (W / 2) * (W / 2);
  for (int y = 0; y < H; y++) {
    int d = y - CY, r2 = R2 - d * d;
    int half = r2 > 0 ? (int)sqrtf((float)r2) + 2 : 0;
    int x0 = max(0, CX - half) & ~1, x1 = min(W, CX + half);
    if (x1 & 1) x1++;
    rowX0[y] = x0;
    rowX1[y] = half ? x1 : x0;
  }
}
// LE layer -> panel-order copy, two pixels at a time, only inside the glass.
static void toPanelOrder(uint16_t *dst, const uint16_t *src) {
  for (int y = 0; y < H; y++) {
    const uint32_t *s32 = (const uint32_t *)(src + y * W + rowX0[y]);
    uint32_t *d32 = (uint32_t *)(dst + y * W + rowX0[y]);
    for (int i = 0, n = (rowX1[y] - rowX0[y]) / 2; i < n; i++) {
      uint32_t v = s32[i];
      d32[i] = ((v & 0x00FF00FFu) << 8) | ((v >> 8) & 0x00FF00FFu);
    }
  }
}
static void composePet(bool be, uint16_t *dst, int stride, int y0, int y1);

// Animated values (home gauge): displayed % moves toward the target, charge sweep on plug-in.
static float dispLeft = 0;
static uint32_t chargeAnimMs = 0;  // start of the "plugged in" effect, 0 = none
static const uint32_t CHARGE_ANIM_MS = 1800;

// ---------------------------------------------------------------- static layer
// Pixel-art look: the built-in 5x7 font scaled by whole numbers, blocky gauges on a 10 px grid.
#define RGB565(r, g, b) ((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3)))
static const uint16_t P_WHITE = RGB565(214, 220, 235), P_DIM = RGB565(112, 120, 140), P_TRACK = RGB565(26, 30, 42);
static const uint16_t P_GREEN = RGB565(72, 168, 112), P_YELLOW = RGB565(212, 172, 78), P_RED = RGB565(206, 92, 88);
static const uint16_t P_BLUE = RGB565(88, 150, 214);
static const uint16_t P_ORANGE = RGB565(217, 119, 87);  // voice input (Claude orange); blue stays for charging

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
// Ring cells are computed once (position + angle), then each frame only paints them.
static int16_t ringX[400], ringY[400];
static float ringA[400];
static int ringN = 0;
static void initRing() {
  const int CELL = 10, ORG = (W - 46 * CELL) / 2;
  for (int j = 0; j < 46; j++)
    for (int i = 0; i < 46; i++) {
      int cx = ORG + i * CELL + CELL / 2, cy = ORG + j * CELL + CELL / 2;
      float dx = cx - CX, dy = cy - CY, d = sqrtf(dx * dx + dy * dy);
      if (d < 205 || d > 226 || ringN >= 400) continue;
      float a = atan2f(dx, -dy) * 0.5f / PI;
      ringX[ringN] = cx; ringY[ringN] = cy; ringA[ringN] = a < 0 ? a + 1.0f : a;
      ringN++;
    }
}
static void drawDial(float frac, bool show, int override = 0, float start = 0) {
  if (!ringN) initRing();
  uint16_t litC = override ? (uint16_t)override : leftColor(frac * 100.0f);
  for (int k = 0; k < ringN; k++) {
    float rel = ringA[k] - start;
    if (rel < 0) rel += 1.0f;
    cv->fillRect(ringX[k] - 4, ringY[k] - 4, 8, 8, show && rel <= frac ? litC : P_TRACK);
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

// Chunky segmented bar: `segs` blocks, the first round(left*segs/100) are lit.
static void segBar(int x, int y, int segs, int sw, int gap, int h, float left, uint16_t color) {
  int lit = left < 0 ? 0 : (int)(left * segs / 100.0f + 0.5f);
  if (left > 0 && lit == 0) lit = 1;
  for (int i = 0; i < segs; i++) cv->fillRect(x + i * (sw + gap), y, sw, h, i < lit ? color : P_TRACK);
}

// 6x8 pixel lightning bolt, scaled.
static void drawBolt(int x, int y, int k, uint16_t c) {
  static const char *rows[8] = {"....##", "...##.", "..##..", ".#####", "...##.", "..##..", ".##...", ".#...."};
  for (int r = 0; r < 8; r++)
    for (int q = 0; q < 6; q++)
      if (rows[r][q] == '#') cv->fillRect(x + q * k, y + r * k, k, k, c);
}

// Pixel battery (4 blocks) + link square, row starting at `y`.
static void drawStatus(int y) {
  int bx = CX - 100;
  if (batPresent) {
    uint16_t bc = batCharging ? P_BLUE : batPct > 30 ? P_GREEN : batPct > 15 ? P_YELLOW : P_RED;
    cv->fillRect(bx, y, 30, 14, P_DIM);
    cv->fillRect(bx + 2, y + 2, 26, 10, P_TRACK);
    cv->fillRect(bx + 30, y + 4, 3, 6, P_DIM);
    int blocks = (batPct + 12) / 25;  // 0..4
    for (int i = 0; i < blocks && i < 4; i++) cv->fillRect(bx + 4 + i * 6, y + 4, 5, 6, bc);
    // while charging, the next block pulses and a bolt follows the percentage
    if (batCharging && blocks < 4 && (millis() / 500) % 2) cv->fillRect(bx + 4 + blocks * 6, y + 4, 5, 6, P_BLUE);
    bool full = vbusIn && !batCharging && batPct >= 95;
    char t[12];
    if (full) snprintf(t, sizeof t, "FULL");
    else snprintf(t, sizeof t, "%d%%", batPct);
    uint16_t tc = batCharging ? P_BLUE : full ? P_GREEN : P_DIM;
    pt(t, bx + 40, y, 2, tc, 0);
    if (batCharging) drawBolt(bx + 40 + (int)strlen(t) * 12 + 2, y - 1, 2, P_BLUE);
  } else {
    pt(vbusIn ? "USB PWR" : "NO BATT", bx, y, 2, P_DIM, 0);
  }
  bool ok = linkFresh();
  cv->fillRect(CX + 22, y + 3, 8, 8, ok ? P_GREEN : P_RED);
  pt(!ok ? "no link" : dataSrc == 1 ? "USB" : "Wi-Fi", CX + 38, y, 2, P_DIM, 0);
}

static void drawHome(const Data &d) {
  uint32_t now = millis();
  bool charging = chargeAnimMs && now - chargeAnimMs < CHARGE_ANIM_MS;
  if (d.n == 0 && !charging) {
    drawDial(0, false);
    pt(d.ok ? "no limits" : "waiting for bridge", CX, 40, 2, P_DIM);
    drawStatus(412);
    return;
  }
  if (charging) {  // plug-in effect: a blue sweep fills the ring, bolt + label
    float t = (now - chargeAnimMs) / (float)CHARGE_ANIM_MS;
    float f = t < 0.7f ? t / 0.7f : 1.0f;
    drawDial(f, true, P_BLUE);
    drawBolt(CX - 18, 30, 6, P_BLUE);
    pt("CHARGING", CX, 392, 2, P_BLUE);
    drawStatus(412);
    return;
  }
  sel %= d.n;
  const Item &a = d.items[sel];
  bool na = a.used < 0;
  if (holdFrac >= 0) drawDial(holdFrac, true, P_WHITE);  // countdown to settings
  else if (pttHeld) drawDial(1.0f, true, P_ORANGE);  // voice input: whole ring glows orange
  else drawDial(na ? 0 : dispLeft / 100.0f, !na, 0);

  char nm[40], pc[12], rem[16], bot[32];
  fullName(a, nm, sizeof nm);
  if (na) snprintf(pc, sizeof pc, "--");
  else snprintf(pc, sizeof pc, "%d%%", (int)(dispLeft + 0.5f));
  pt(nm, CX, 32, 2, P_DIM);
  pt(pc, CX, 50, 4, na ? P_DIM : leftColor(dispLeft));
  if (na) snprintf(bot, sizeof bot, "unavailable");
  else { remainOf(a, rem, sizeof rem); snprintf(bot, sizeof bot, "resets in %s", rem); }
  if (holdFrac >= 0) pt("HOLD: SETTINGS", CX, 392, 2, P_WHITE);
  else pt(bot, CX, 392, 2, P_DIM);
  drawStatus(412);

  // pips: which limit is shown
  int n = d.n > 8 ? 8 : d.n, gap = 12, x0 = CX - (n - 1) * gap / 2;
  for (int i = 0; i < n; i++) cv->fillRect(x0 + i * gap - 3, 436, 6, 6, i == sel ? P_WHITE : P_TRACK);
}

static const int ROWS_PER_PAGE = 6;
static int pageCount(int n) { return n <= 0 ? 1 : (n + ROWS_PER_PAGE - 1) / ROWS_PER_PAGE; }

static void drawBars(const Data &d) {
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

// Settings rows (touch targets share these rectangles).
static const int SET_X = 83, SET_W = 300, SET_H = 34, SET_Y0 = 62, SET_PITCH = 40, SET_ROWS = 8;
static volatile bool wifiNoneInRange = false;  // the last scan found no saved network
static String wifiStatusLine() {
  if (!cfg.nNets) return "not configured";
  if (WiFi.status() == WL_CONNECTED) return WiFi.localIP().toString();
  return wifiNoneInRange ? "no saved Wi-Fi here" : "connecting...";
}
static void drawSettings() {
  pt("SETTINGS", CX, 34, 2, P_WHITE);
  char sendToLabel[16] = "latest";
  {
    portENTER_CRITICAL(&dataMux);
    if (!strcmp(data.target, "new")) strlcpy(sendToLabel, "new chat", sizeof sendToLabel);
    else if (strcmp(data.target, "latest")) strlcpy(sendToLabel, "chosen", sizeof sendToLabel);
    portEXIT_CRITICAL(&dataMux);
  }
  char rows[SET_ROWS][32];
  snprintf(rows[0], 32, "Wi-Fi setup");
  snprintf(rows[1], 32, "Sleep: %s", SLEEP_NAMES[cfg.sleep]);
  snprintf(rows[2], 32, "Bright: %s", BRIGHT_NAMES[cfg.bright]);
  snprintf(rows[3], 32, "Voice: %s", cfg.voiceAuto ? "auto send" : "approve");
  snprintf(rows[4], 32, "Send to: %s", sendToLabel);
  snprintf(rows[5], 32, "Pet: %s", pet.ok ? pet.name : "-");
  snprintf(rows[6], 32, "Forget all Wi-Fi");
  snprintf(rows[7], 32, "Back");
  for (int i = 0; i < SET_ROWS; i++) {
    int y = SET_Y0 + i * SET_PITCH;
    cv->fillRect(SET_X, y, SET_W, SET_H, P_TRACK);
    cv->fillRect(SET_X, y, 4, SET_H, i == SET_ROWS - 1 ? P_DIM : P_BLUE);
    pt(rows[i], SET_X + 20, y + SET_H / 2 - 7, 2, P_WHITE, 0);
  }
  xSemaphoreTake(cfgMtx, portMAX_DELAY);
  String ssid = cfg.ssid.isEmpty() ? String("-") : cfg.ssid;
  int saved = cfg.nNets;
  xSemaphoreGive(cfgMtx);
  unsigned maxLen = saved > 1 ? 10 : 14;  // the round panel is ~26 characters wide down here
  if (ssid.length() > maxLen) ssid = ssid.substring(0, maxLen);
  String info = "Wi-Fi " + ssid;
  if (saved > 1) info += " (" + String(saved) + " saved)";
  pt(info.c_str(), CX, 392, 2, P_DIM);
  pt(wifiStatusLine().c_str(), CX, 412, 2, P_DIM);
}

// ---- Wi-Fi setup portal (phone joins the device's AP and fills a form)
static WebServer server(80);
static DNSServer dns;  // answers every name with the device, so the phone's sign-in sheet opens the form
static volatile bool portalOn = false;
static uint32_t portalSavedMs = 0;
static char apName[24], apPass[12];
static String scanOptions;

// QR code of the device's own Wi-Fi: phone cameras offer to join it.
static const int QR_MAX = 41;  // version 6
static uint8_t qrMods[QR_MAX * QR_MAX];
static int qrN = 0;
static void qrKeep(esp_qrcode_handle_t q) {
  int n = esp_qrcode_get_size(q);
  if (n > QR_MAX) return;
  for (int y = 0; y < n; y++)
    for (int x = 0; x < n; x++) qrMods[y * n + x] = esp_qrcode_get_module(q, x, y);
  qrN = n;
}
static void makeQr(const char *text) {
  esp_qrcode_config_t c = {qrKeep, 6, ESP_QRCODE_ECC_LOW};
  qrN = 0;
  esp_qrcode_generate(&c, text);
}
// Dark modules on a white field with a 3-module quiet zone (cameras want dark-on-light).
static int drawQr(int cx, int top, int scale) {
  if (!qrN) return 0;
  int side = (qrN + 6) * scale, x0 = cx - side / 2;
  cv->fillRect(x0, top, side, side, 0xFFFF);
  for (int y = 0; y < qrN; y++)
    for (int x = 0; x < qrN; x++)
      if (qrMods[y * qrN + x]) cv->fillRect(x0 + (x + 3) * scale, top + (y + 3) * scale, scale, scale, 0x0000);
  return side;
}

static String htmlEscape(String s) {
  s.replace("&", "&amp;"); s.replace("<", "&lt;"); s.replace(">", "&gt;"); s.replace("\"", "&quot;");
  return s;
}
static String portalPage() {
  String h = F("<!doctype html><meta name=viewport content='width=device-width,initial-scale=1'><title>tamacode</title>"
               "<style>body{font:16px system-ui;background:#10131c;color:#dde;margin:0;padding:20px;max-width:420px}"
               "input,button{width:100%;box-sizing:border-box;padding:12px;margin:6px 0 14px;font-size:16px;border-radius:8px;border:1px solid #345;background:#1b2030;color:#eef}"
               "button{background:#3a78c8;border:0;font-weight:700}h1{font-size:20px}h2{font-size:16px;margin-top:28px}small{color:#889}"
               ".net{display:flex;align-items:center;gap:10px;padding:8px 0;border-top:1px solid #234}.net span{flex:1;overflow-wrap:anywhere}"
               ".net button{width:auto;margin:0;padding:8px 12px;background:#5a2a34}"
               ".pick{display:block;width:100%;text-align:left;margin:0 0 6px;padding:10px 12px;background:#1b2030;font-weight:400}"
               ".pick b{float:right;color:#889;font-weight:400}</style>"
               "<h1>tamacode Wi-Fi setup</h1><form method=post action=/save>"
               "<label>Wi-Fi name (SSID)</label><input id=s name=ssid required autocapitalize=off autocorrect=off>"
               "<small>Nearby (tap to pick):</small><div>");
  h += scanOptions.length() ? scanOptions : String(F("<small> none found</small>"));
  h += F("</div><small>Hotspot of this phone not listed? Type its name (iPhone: Settings > General > About > Name). "
         "tamacode needs 2.4 GHz: on iPhone turn on Maximize Compatibility.</small>"
         "<label style='display:block;margin-top:14px'>Password</label><input name=pass type=password value=''><small>For a saved network, leave empty to keep its password.</small>"
         "<label style='display:block;margin-top:14px'>Bridge URL</label><input id=u name=url value=\"");
  xSemaphoreTake(cfgMtx, portMAX_DELAY);
  h += htmlEscape(cfg.url);
  h += F("\" placeholder='http://192.168.0.10:8787/state?key=...'><small>The bridge prints this URL when it starts. Empty: use another saved network's URL.</small>"
         "<button>Save</button></form><form method=post action=/scan><button style='background:#2a3550'>Rescan nearby Wi-Fi</button></form>");
  h += "<h2>Saved networks (" + String(cfg.nNets) + "/" + String(MAX_NETS) + ")</h2>";
  if (!cfg.nNets) h += F("<small>None yet.</small>");
  for (int i = 0; i < cfg.nNets; i++) {
    String e = htmlEscape(cfg.nets[i].ssid);
    h += "<form class=net method=post action=/forget data-u=\"" + htmlEscape(cfg.nets[i].url) + "\"><span>" + e +
         "</span><input type=hidden name=ssid value=\"" + e + "\"><button>Forget</button></form>";
  }
  if (cfg.nNets >= MAX_NETS) h += F("<small>Full: saving a new network forgets the one used least recently.</small>");
  xSemaphoreGive(cfgMtx);
  // picking a saved network fills in its bridge URL
  h += F("<script>s.oninput=()=>{for(const f of document.querySelectorAll('.net'))if(f.ssid.value==s.value)u.value=f.dataset.u};"
         "for(const b of document.querySelectorAll('.pick'))b.onclick=()=>{s.value=b.dataset.s;s.oninput();document.querySelector('[name=pass]').focus()}</script>");
  return h;
}
static void portalRoot() { server.send(200, "text/html", portalPage()); }
static void portalForget() {
  String ssid = server.arg("ssid");
  xSemaphoreTake(cfgMtx, portMAX_DELAY);
  int i = findNet(ssid);
  if (i >= 0) {
    removeNet(i);
    if (ssid == cfg.ssid) { cfg.ssid = ""; cfg.pass = ""; cfg.url = ""; }
  }
  xSemaphoreGive(cfgMtx);
  if (i >= 0) saveCfg();
  server.sendHeader("Location", "/");
  server.send(303);
}
// Saves (or updates) a network and makes it the one to join next. An empty pass keeps a saved one.
static void saveNet(const String &ssid, const String &pass, const String &url) {
  xSemaphoreTake(cfgMtx, portMAX_DELAY);
  int i = findNet(ssid);
  if (i < 0) {  // new: goes in front, dropping the least recently used one when full
    if (cfg.nNets == MAX_NETS) cfg.nNets--;
    i = cfg.nNets++;
    cfg.nets[i] = {ssid, pass, url};
  } else {
    if (pass.length()) cfg.nets[i].pass = pass;
    cfg.nets[i].url = url;
  }
  netToFront(i);
  useNet(0);
  xSemaphoreGive(cfgMtx);
  saveCfg();
}
static void portalSave() {
  String ssid = server.arg("ssid"), pass = server.arg("pass"), url = server.arg("url");
  ssid.trim(); url.trim();
  if (ssid.isEmpty()) { server.send(400, "text/plain", "SSID required"); return; }
  saveNet(ssid, pass, url);  // joined when the portal closes
  server.send(200, "text/html", F("<!doctype html><meta name=viewport content='width=device-width,initial-scale=1'>"
                                  "<body style='font:18px system-ui;background:#10131c;color:#dde;padding:24px'>"
                                  "<h2>Saved.</h2>tamacode is connecting. You can close this page."));
  portalSavedMs = millis();
}

// Nearby networks as tap targets, strongest first, each name once.
static void scanNearby() {
  int n = WiFi.scanNetworks();
  if (n < 0) { delay(500); n = WiFi.scanNetworks(); }
  scanOptions = "";
  String seen = "\n";
  for (int i = 0, shown = 0; i < n && shown < 15; i++) {
    String id = WiFi.SSID(i);
    if (id.isEmpty() || seen.indexOf("\n" + id + "\n") >= 0) continue;
    seen += id + "\n";
    int r = WiFi.RSSI(i), bars = r > -60 ? 3 : r > -72 ? 2 : 1;
    String e = htmlEscape(id);
    scanOptions += "<button type=button class=pick data-s=\"" + e + "\">" + e + "<b>" + String("|||").substring(0, bars) +
                   (WiFi.encryptionType(i) == WIFI_AUTH_OPEN ? " open" : "") + "</b></button>";
    shown++;
  }
  WiFi.scanDelete();
}
static void portalScan() {
  scanNearby();
  server.sendHeader("Location", "/");
  server.send(303);
}
static void portalRedirect() {  // captive-portal probes (and any other URL) land on the form
  server.sendHeader("Location", "http://192.168.4.1/");
  server.send(302);
}
static int portalPhones = 0;

static void startPortal() {
  if (portalOn) return;
  uint8_t mac[6];
  WiFi.macAddress(mac);
  snprintf(apName, sizeof apName, "tamacode-%02X%02X", mac[4], mac[5]);
  snprintf(apPass, sizeof apPass, "%08lu", (unsigned long)(esp_random() % 100000000UL));
  portalOn = true;  // first: the Wi-Fi task stops looking for networks
  WiFi.setAutoReconnect(false);  // a join attempt hops channels and drops the phone off our AP
  esp_wifi_disconnect();
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(apName, apPass);
  scanNearby();
  char q[64];
  snprintf(q, sizeof q, "WIFI:T:WPA;S:%s;P:%s;;", apName, apPass);
  makeQr(q);
  dns.setErrorReplyCode(DNSReplyCode::NoError);
  dns.start(53, "*", WiFi.softAPIP());
  server.on("/", HTTP_GET, portalRoot);
  server.on("/save", HTTP_POST, portalSave);
  server.on("/forget", HTTP_POST, portalForget);
  server.on("/scan", HTTP_POST, portalScan);
  server.onNotFound(portalRedirect);
  server.begin();
  portalSavedMs = 0;
  portalPhones = 0;
}
static void stopPortal() {
  if (!portalOn) return;
  server.stop();
  dns.stop();
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  portalOn = false;
  wifiReconf = true;
}

static void drawSetup() {
  pt("WI-FI SETUP", CX, 50, 2, P_WHITE);
  if (portalSavedMs) {
    pt("Saved!", CX, CY - 20, 3, P_GREEN);
    pt("connecting...", CX, CY + 20, 2, P_DIM);
    return;
  }
  if (portalPhones > 0) {  // a phone joined: the form is next
    pt("Phone connected", CX, 150, 3, P_GREEN);
    pt("The setup page opens", CX, 210, 2, P_WHITE);
    pt("on the phone.", CX, 234, 2, P_WHITE);
    pt("If not, open", CX, 280, 2, P_DIM);
    pt("192.168.4.1", CX, 308, 3, P_WHITE);
    pt("tap screen to cancel", CX, 392, 2, P_DIM);
    return;
  }
  int side = drawQr(CX, 76, 6);
  int y = 76 + side + 22;
  pt("Scan with phone camera", CX, y, 2, P_WHITE);
  pt(apName, CX, y + 30, 2, P_DIM);
  pt((String("pass ") + apPass).c_str(), CX, y + 52, 2, P_DIM);
  pt("tap to cancel", CX, y + 84, 2, P_DIM);
}

// ---------------------------------------------------------------- voice input
// Hold BOOT: record. Release: the audio goes to the bridge (T3 transcribes it), the text comes back,
// a 3 s countdown runs (tap = cancel), then the bridge sends it to the latest T3 thread.
enum VState { V_NONE, V_REC, V_UP, V_TEXT, V_SENDING, V_DONE, V_ERR };
static VState vs = V_NONE;
static uint32_t vsMs = 0, vId = 0, vBaseId = 0;
static char vText[1536], vTo[64], vErr[64];
static uint8_t vRun = 0;  // chosen chat is working now: offer QUEUE / STEER instead of SEND
static const uint32_t VOICE_CONFIRM_MS = 3000;
static char detId[64] = "";      // chat shown in the detail view
static char voiceTo[64] = "";    // a recording made from the detail view goes to this chat
static Screen voiceReturn = HOME;  // where the voice flow ends up afterwards

static const uint8_t *JP_FONT = u8g2_font_b16_t_japanese3;  // 16 px at 1x: crisp, and the most kanji
static const int JP_LINE_H = 21, V_VISIBLE = 11, V_TEXT_X = 93, V_TEXT_W = 280, V_TEXT_Y = 92;
static int vLineStart[96], vLineLen[96], vNLines = 0, vScroll = 0;

// Every Japanese draw and measurement goes through this: the pixel font leaves its 2x/4x text size
// behind, which used to blow the 16 px glyphs up (and make lines overlap).
static void jpFont() {
  cv->setFont(JP_FONT);
  cv->setTextSize(1);
  cv->setUTF8Print(true);
}

// Japanese text (UTF-8). (x, y) = top-left.
static void jt(const char *s, int x, int y, uint16_t color) {
  jpFont();
  cv->setTextColor(color);
  cv->setCursor(x, y + 14);
  cv->print(s);
  cv->setUTF8Print(false);
}

static int utf8Len(uint8_t c) { return c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : 4; }

// Advance of one UTF-8 glyph in the current font: the bounds of "gg" minus those of "g" (a glyph's
// own bounds are narrower than the step to the next one, which made lines overflow their boxes).
static int glyphMeasure(const char *p, int cl);
static int glyphW(const char *p, int cl) {
  // u8g2 looks glyphs up with a linear scan, so measuring is slow: remember advances by code point
  static uint32_t key[512];
  static uint8_t adv[512];
  uint32_t cp = (uint8_t)p[0];
  if (cl == 2) cp = ((cp & 0x1F) << 6) | (p[1] & 0x3F);
  else if (cl == 3) cp = ((cp & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F);
  else if (cl == 4) cp = ((cp & 0x07) << 18) | ((p[1] & 0x3F) << 12) | ((p[2] & 0x3F) << 6) | (p[3] & 0x3F);
  uint32_t i = (cp * 2654435761u) >> 23;
  if (key[i] == cp + 1) return adv[i];
  int a = glyphMeasure(p, cl);
  key[i] = cp + 1;
  adv[i] = a;
  return a;
}
static int glyphMeasure(const char *p, int cl) {
  static int spaceW = -1;
  char b[10];
  int16_t x1, y1;
  uint16_t w1, w2, h;
  if (p[0] == ' ') {
    if (spaceW < 0) {
      cv->getTextBounds("a a", 0, 0, &x1, &y1, &w2, &h);
      cv->getTextBounds("aa", 0, 0, &x1, &y1, &w1, &h);
      spaceW = w2 > w1 ? w2 - w1 : 4;
    }
    return spaceW;
  }
  memcpy(b, p, cl);
  memcpy(b + cl, p, cl);
  b[cl] = 0;
  cv->getTextBounds(b, 0, 0, &x1, &y1, &w1, &h);
  b[cl] = p[0];
  b[2 * cl] = 0;
  cv->getTextBounds(b, 0, 0, &x1, &y1, &w2, &h);
  return w1 && w2 > w1 ? w2 - w1 : 7;
}

// Japanese text centred on cx.
static void jtc(const char *s, int cx, int y, uint16_t color) {
  jpFont();
  int16_t x1, y1;
  uint16_t w, h;
  cv->getTextBounds(s, 0, 0, &x1, &y1, &w, &h);
  cv->setUTF8Print(false);
  jt(s, cx - (x1 + (int)w) / 2, y, color);
}

// Break `s` into lines at most maxW px wide (and at '\n'). Line k is s[starts[k] .. +lens[k]) with
// offsets relative to `s`; returns how many of the `cap` slots were filled. Measuring is slow, so
// callers wrap once when text arrives, not every frame.
static int wrapText(const char *s, int maxW, int *starts, int *lens, int cap) {
  jpFont();
  int i = 0, len = strlen(s), n = 0;
  while (i < len && n < cap) {
    int start = i, w = 0, end = i, lastSp = -1;
    while (i < len) {
      if (s[i] == '\n') { end = i; i++; goto lineDone; }
      int cl = utf8Len(s[i]);
      if (i + cl > len) cl = len - i;
      int gw = glyphW(s + i, cl);
      if (w + gw > maxW && i > start) {
        // don't split an English word: go back to the last space if it is not too far back
        bool midWord = cl == 1 && s[i] != ' ' && (uint8_t)s[i - 1] < 0x80 && s[i - 1] != ' ';
        if (midWord && lastSp > start + (i - start) / 2) { end = lastSp; i = lastSp; }
        break;
      }
      if (s[i] == ' ') lastSp = i + 1;
      w += gw;
      i += cl;
      end = i;
    }
  lineDone:
    starts[n] = start;
    lens[n] = end - start;
    n++;
  }
  cv->setUTF8Print(false);
  return n;
}
static void wrapVoiceText() {
  int n = wrapText(vText, V_TEXT_W, vLineStart, vLineLen, 96);
  vNLines = n ? n : 1;
  vScroll = 0;
}

static void fitLine(const char *s, int maxW, char *out, size_t cap) {
  jpFont();
  int i = 0, w = 0, len = strlen(s);
  while (i < len) {
    int cl = utf8Len(s[i]);
    int gw = glyphW(s + i, cl);
    if (w + gw > maxW || (size_t)(i + cl + 1) >= cap) break;
    w += gw;
    i += cl;
  }
  memcpy(out, s, i);
  out[i] = 0;
  cv->setUTF8Print(false);
}

static const int BTN_Y = 354, BTN_H = 34, BTN_W = 104, BTN_CANCEL_X = 118, BTN_SEND_X = 244;
// three buttons when the chat is busy: CANCEL / QUEUE (run after the current turn) / STEER (redirect it)
static const int BTN3_W = 80, BTN3_X[3] = {103, 193, 283};
static void drawButton(int x, int w, const char *label, uint16_t fill, uint16_t edge) {
  cv->fillRect(x, BTN_Y, w, BTN_H, fill);
  if (edge) cv->fillRect(x, BTN_Y, 4, BTN_H, edge);
  pt(label, x + w / 2 + (edge ? 2 : 0), BTN_Y + 10, 2, P_WHITE);
}
static int maxVoiceScroll() { return vNLines > V_VISIBLE ? vNLines - V_VISIBLE : 0; }

static void drawVoice() {
  uint32_t now = millis();
  if (vs == V_UP || vs == V_SENDING) {
    drawDial(0.22f, true, P_ORANGE, fmodf(now / 1400.0f, 1.0f));  // spinner
    pt(vs == V_UP ? "LISTENING..." : "SENDING...", CX, CY - 7, 2, P_WHITE);
    return;
  }
  if (vs == V_DONE) { drawDial(1.0f, true, P_GREEN); pt("SENT", CX, CY - 14, 4, P_GREEN); return; }
  if (vs == V_ERR) {
    drawDial(1.0f, true, P_RED);
    pt("VOICE ERROR", CX, CY - 40, 2, P_RED);
    char e[48];
    fitLine(vErr, 260, e, sizeof e);
    jt(e, CX - 130, CY - 4, P_DIM);
    return;
  }
  if (vs != V_TEXT) return;

  if (cfg.voiceAuto) {
    float left = 1.0f - (float)(now - vsMs) / VOICE_CONFIRM_MS;
    drawDial(left < 0 ? 0 : left, true, P_WHITE);  // countdown to sending
  } else {
    drawDial(0, false);
  }
  char to[96], tl[96];
  snprintf(to, sizeof to, "> %s", vTo);
  fitLine(to, vRun ? V_TEXT_W - 52 : V_TEXT_W, tl, sizeof tl);
  jt(tl, V_TEXT_X, 58, P_DIM);
  if (vRun) jt("作業中", V_TEXT_X + V_TEXT_W - 44, 58, P_ORANGE);  // the chosen chat is working
  cv->drawFastHLine(V_TEXT_X, 78, V_TEXT_W, P_TRACK);  // header rule (tap the title to change the chat)

  for (int r = 0; r < V_VISIBLE; r++) {
    int li = vScroll + r;
    if (li >= vNLines) break;
    char line[160];
    int l = vLineLen[li] < 159 ? vLineLen[li] : 159;
    memcpy(line, vText + vLineStart[li], l);
    line[l] = 0;
    jt(line, V_TEXT_X, V_TEXT_Y + r * JP_LINE_H, P_WHITE);
  }
  if (vNLines > V_VISIBLE) {  // scroll bar
    int th = V_VISIBLE * JP_LINE_H;
    cv->fillRect(378, V_TEXT_Y, 4, th, P_TRACK);
    int h = th * V_VISIBLE / vNLines;
    if (h < 10) h = 10;
    int y = V_TEXT_Y + (th - h) * vScroll / maxVoiceScroll();
    cv->fillRect(378, y, 4, h, P_DIM);
  }
  if (cfg.voiceAuto) {
    pt("tap to cancel", CX, 392, 2, P_DIM);
  } else {
    if (vRun) {
      jtc("QUEUE=次に実行  STEER=軌道修正", CX, 332, P_DIM);
      drawButton(BTN3_X[0], BTN3_W, "CANCEL", P_TRACK, P_RED);
      drawButton(BTN3_X[1], BTN3_W, "QUEUE", RGB565(44, 110, 72), 0);
      drawButton(BTN3_X[2], BTN3_W, "STEER", RGB565(150, 84, 52), 0);
    } else {
      drawButton(BTN_CANCEL_X, BTN_W, "CANCEL", P_TRACK, P_RED);
      drawButton(BTN_SEND_X, BTN_W, "SEND", RGB565(44, 110, 72), 0);
    }
  }
}

static uint32_t perfStaticUs = 0, perfFlushUs = 0, perfPetUs = 0;

// What the panel currently shows of the static layer. Most frames change only the ring, a number or
// a spinner, so only rows bands that differ are sent (a full 466x466 push takes ~56 ms).
static uint16_t *shown = nullptr, *bandBuf = nullptr;
static bool forceFullFlush = true;
static int shownScreen = -1;
static void pushSpan(int x0, int x1, int y0, int y1) {  // [x0, x1) x [y0, y1)
  int minx = x1, maxx = -1, n = x1 - x0;
  for (int y = y0; y < y1; y++) {
    const uint16_t *a = bg + y * W + x0, *b = shown + y * W + x0;
    if (!memcmp(a, b, n * 2)) continue;  // fast path: most rows are unchanged
    int i = 0, j = n - 1;
    while (i < n && a[i] == b[i]) i++;
    while (j > i && a[j] == b[j]) j--;
    if (x0 + i < minx) minx = x0 + i;
    if (x0 + j > maxx) maxx = x0 + j;
  }
  if (maxx < 0) return;
  minx &= ~1;  // the panel garbles windows that start on an odd column or have an odd width
  maxx |= 1;
  if (maxx >= x1) maxx = x1 - 1;
  int w = maxx - minx + 1, h = y1 - y0;
  for (int y = y0; y < y1; y++) {
    const uint16_t *src = bg + y * W + minx;
    uint16_t *out = bandBuf + (y - y0) * w;
    for (int i = 0; i < w; i++) out[i] = __builtin_bswap16(src[i]);
    memcpy(shown + y * W + minx, src, w * 2);
    if (pageA) memcpy(pageA + y * W + minx, out, w * 2);
  }
  gfx->draw16bitBeRGBBitmap(minx, y0, bandBuf, w, h);
}
static void flushDiff() {
  bool petArea = pet.ok && screen == HOME;  // the pet's rectangle is owned by drawPetFrame()
  int y = 0;
  while (y < H) {
    int y1 = y + 8 < H ? y + 8 : H;
    if (y < PET_Y && y1 > PET_Y) y1 = PET_Y;
    if (y < PET_Y + PET_RH && y1 > PET_Y + PET_RH) y1 = PET_Y + PET_RH;
    if (petArea && y >= PET_Y && y < PET_Y + PET_RH) {
      pushSpan(0, PET_X, y, y1);
      pushSpan(PET_X + PET_RW, W, y, y1);
    } else {
      pushSpan(0, W, y, y1);
    }
    y = y1;
  }
}
static void drawThreads(const Data &d);
static void drawChatList(const Data &d);
static void drawDetail();
static void drawPrs(const Data &d);
// Draw the current screen into the static layer (bg) without sending it anywhere.
static void renderLayer() {
  static Data d;  // only the loop draws; too big for the stack
  portENTER_CRITICAL(&dataMux);
  d = data;
  portEXIT_CRITICAL(&dataMux);

  cv->fillScreen(C_BLACK);
  switch (screen) {
    case HOME: drawHome(d); break;
    case BARS: drawBars(d); if (holdFrac >= 0) drawDial(holdFrac, true, P_WHITE); break;
    case SETTINGS: drawSettings(); break;
    case SETUP: drawSetup(); break;
    case VOICE: drawVoice(); break;
    case THREADS: drawThreads(d); break;
    case TLIST: drawChatList(d); break;
    case DETAIL: drawDetail(); break;
    case PRS: drawPrs(d); break;
  }
  if (pttHeld && screen == DETAIL) drawDial(1.0f, true, P_ORANGE);  // talking to this chat
}

static void pushPage(const uint16_t *page);
static void drawStatic() {
  uint32_t t0 = micros();
  renderLayer();
  uint32_t t1 = micros();
  if (shown && !forceFullFlush && screen == shownScreen) {
    flushDiff();
    perfFlushUs = micros() - t1;
    perfStaticUs = micros() - t0;
    return;
  }
  forceFullFlush = false;
  shownScreen = screen;

  // Full flush: the layer and the current pet frame together so the pet never blinks out.
  bool withPet = pet.ok && screen == HOME;
  if (withPet) {
    for (int y = 0; y < PET_RH; y++) memcpy(petBg + y * PET_RW, bg + (PET_Y + y) * W + PET_X, PET_RW * 2);
    composePet(false, bg + PET_Y * W + PET_X, W, 0, PET_RH);  // in place: each pixel reads its backdrop first
  }
  if (pageA) {  // into the mirror, then out of it (same speed as cv->flush, and the mirror stays exact)
    toPanelOrder(pageA, bg);
    pushPage(pageA);
  } else cv->flush();
  perfFlushUs = micros() - t1;
  perfStaticUs = micros() - t0;
  if (withPet) for (int y = 0; y < PET_RH; y++) memcpy(bg + (PET_Y + y) * W + PET_X, petBg + y * PET_RW, PET_RW * 2);
  if (shown) memcpy(shown, bg, W * H * 2);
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
static uint32_t nextFrameMs = 0, nextWaveMs = 0;

// Touch-to-look: the 16 "look around" frames (rows 9-10) run clockwise from straight up, 22.5 deg apart.
static int lookIdx = -1;
static uint32_t lookUntilMs = 0;
static int lastLookDrawn = -1;
static void lookAt(int x, int y) {
  if (!pet.frames[LOOK_R] || !pet.frames[LOOK_L]) return;  // older atlases have no look rows
  float dx = x - CX, dy = y - (CY - 50);  // aim from about head height
  float a = atan2f(dx, -dy) * 180.0f / PI;
  if (a < 0) a += 360.0f;
  lookIdx = (int)(a / 22.5f + 0.5f) % 16;
  lookUntilMs = millis() + 1200;
}

static void playOnce(PetState s) { curState = s; curFrame = 0; oneShot = true; nextFrameMs = 0; }

// be = big-endian output: the panel wants MSB first, and handing it pre-swapped pixels lets the QSPI
// driver DMA them straight out instead of swapping every pixel on the CPU.
static int petBob = 0;  // gentle vertical float while idle (pixels), so the pet moves between frames
// Rows [y0, y1) of the pet over the layer in bg, into dst (row y0 at dst, rows stride pixels apart).
static void composePet(bool be, uint16_t *dst0, int stride, int y0, int y1) {
  const uint16_t *src = petFrame(curState, curFrame);
  for (int y = y0; y < y1; y++) {
    const uint16_t *back = bg + (PET_Y + y) * W + PET_X;
    int sy = y - petBob;
    int r = sy >= 0 && sy < PET_RH ? petRow[sy] : -1;
    const uint16_t *row = src + (r < 0 ? 0 : r) * pet.w;
    uint16_t *dst = dst0 + (y - y0) * stride;
    for (int x = 0; x < PET_RW; x++) {
      int c = petCol[x];
      uint16_t px = r >= 0 && c >= 0 ? row[c] : 0;
      if (!px) px = back[x];
      dst[x] = be ? __builtin_bswap16(px) : px;
    }
  }
}

static void drawPetFrame() {
  if (!pet.ok || screen != HOME) return;
  uint32_t t0 = micros();
  for (int y = 0; y < PET_RH; y += PET_STRIP) {
    int y1 = min(PET_RH, y + PET_STRIP);
    composePet(true, petStrip, PET_RW, y, y1);
    gfx->draw16bitBeRGBBitmap(PET_X, PET_Y + y, petStrip, PET_RW, y1 - y);
  }
  perfPetUs = micros() - t0;
}

// Idle should look alive, not twitchy: a slow two-frame breath and an occasional blink.
static void stepIdle(uint32_t now) {
  static uint32_t breatheAt = 0, blinkAt = 0, blinkEnd = 0;
  static int breath = 0, shownFrame = -1;
  if (blinkAt == 0) blinkAt = now + 3000 + random(3000);
  if (now >= breatheAt) { breatheAt = now + 1100; breath ^= 1; }
  if (now >= blinkAt) { blinkEnd = now + 160; blinkAt = now + 3500 + random(5000); }
  int f = now < blinkEnd ? 2 : breath;
  int bob = (int)lroundf(3.0f * sinf(now * (2.0f * PI / 2800.0f)));  // slow 2.8 s float, +-3 px
  if (f != shownFrame || curState != IDLE || bob != petBob) { shownFrame = f; curState = IDLE; curFrame = f; petBob = bob; drawPetFrame(); }
}

static void stepAnimation(uint32_t now, const char *act) {
  if (screen != HOME) return;
  if (lookIdx >= 0) {
    if (now < lookUntilMs) {
      if (lookIdx != lastLookDrawn && pet.ok) {
        curState = lookIdx < 8 ? LOOK_R : LOOK_L;
        curFrame = lookIdx % 8;
        petBob = 0;
        oneShot = false;
        lastLookDrawn = lookIdx;
        drawPetFrame();
      }
      return;
    }
    lookIdx = -1; lastLookDrawn = -1; curState = baseState(act); curFrame = 0; nextFrameMs = 0;
  }
  if (!pet.ok) return;
  if (!oneShot && baseState(act) == IDLE) {
    if (nextWaveMs == 0) nextWaveMs = now + 20000 + random(20000);
    if (now > nextWaveMs) { nextWaveMs = now + 20000 + random(20000); playOnce(WAVE); }
    else { stepIdle(now); return; }
  }
  if (now < nextFrameMs) return;
  nextFrameMs = now + 150;
  petBob = 0;
  drawPetFrame();
  curFrame++;
  if (curFrame >= pet.frames[curState]) {
    curFrame = 0;
    if (oneShot) { oneShot = false; curState = baseState(act); }
  }
  if (!oneShot && curState != baseState(act)) { curState = baseState(act); curFrame = 0; }
}

// ---------------------------------------------------------------- input
static TouchDrvCST92xx touch;

// PWR button goes through the AXP2101 PMIC: poll its IRQ status.
static XPowersPMU pmu;
static bool pmuOk = false;

struct PwrEvents { bool any, shortPress, longPress, pos, neg; };
static PwrEvents pwrPoll() {
  PwrEvents e{false, false, false, false, false};
  if (!pmuOk) return e;
  pmu.getIrqStatus();
  bool pos = pmu.isPekeyPositiveIrq(), neg = pmu.isPekeyNegativeIrq();
  bool lng = pmu.isPekeyLongPressIrq();
  e.shortPress = pmu.isPekeyShortPressIrq();
  e.longPress = lng;
  e.pos = pos;
  e.neg = neg;
  e.any = pos || neg || lng || e.shortPress;
  if (e.any) pmu.clearIrqStatus();
  return e;
}

// ---------------------------------------------------------------- power / sleep
enum Power { AWAKE, DIMMED, SLEEP };
static Power power = AWAKE;
static uint32_t lastActiveMs = 0;
static const uint8_t BRIGHT_DIM = 20;

static uint32_t offAfterMs() { return SLEEP_S[cfg.sleep] * 1000UL; }  // 0 = never
static uint32_t dimAfterMs() { uint32_t o = offAfterMs(); return o > 20000 ? o - 10000 : o * 2 / 3; }
static void applyBrightness() { gfx->setBrightness(BRIGHTS[cfg.bright]); }

// Screen off on battery ("low power"): touch is not polled (only the buttons wake us), Wi-Fi is switched
// off, and the CPU light-sleeps between button checks. On USB power none of this happens: the serial
// bridge needs the USB link, and touch may still wake the screen.
// The CST9217's own sleep command is never used: on this board its reset line does not bring it back,
// so it would stay deaf until the battery is disconnected. Left alone it idles in its own low-power scan.
static volatile bool wifiWanted = true, wifiIsOff = false;
static bool lowPower = false;
static uint32_t napUntilMs = 0;       // dev: "@@NAP <s>" naps even on USB power until then
static uint32_t napCount = 0, napGpio = 0;
static void enterLowPower() {
  if (lowPower) return;
  lowPower = true;
  wifiWanted = false;
  micPower(false);
}
static void exitLowPower() {
  if (!lowPower) return;
  lowPower = false;
  wifiWanted = true;
}
// One light sleep: back after 250 ms (to poll the PWR button through the PMIC) or at once on BOOT.
static void nap() {
  esp_sleep_enable_timer_wakeup(250 * 1000);
  gpio_wakeup_enable((gpio_num_t)BOOT_PIN, GPIO_INTR_LOW_LEVEL);
  esp_sleep_enable_gpio_wakeup();
  esp_light_sleep_start();
  if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_GPIO) napGpio++;
  gpio_wakeup_disable((gpio_num_t)BOOT_PIN);
  napCount++;
}

// Panel power. Arduino_CO5300::displayOn/Off wrap SLPIN/SLPOUT with 240 ms of delays, and while
// the panel sleeps it ignores pixel writes, so the old frame would come back on wake.
//   off: brightness 0, DISPOFF, SLPIN
//   on : SLPOUT, (panel still dark) push a full 0% frame, DISPON, brightness
static void panelOff() {
  gfx->setBrightness(0);
  bus->sendCommand(0x28);  // DISPOFF
  delay(10);
  bus->sendCommand(0x10);  // SLPIN
}
static void panelOn() {
  bus->sendCommand(0x11);  // SLPOUT
  delay(20);               // let the panel accept writes again
  dispLeft = 0;            // gauge grows back in like a boot animation
  forceFullFlush = true;   // the panel's memory no longer matches what we think is shown
  drawStatic();
  bus->sendCommand(0x29);  // DISPON
}

static void setPower(Power p) {
  if (p == power) return;
  if (p == SLEEP && slide.on) { slide.on = false; screen = slide.from; }  // panelOn redraws in full
  if (p == AWAKE && power == DIMMED) { dispLeft = 0; drawStatic(); }  // visible: draw 0% before brightening
  if (power == SLEEP) { exitLowPower(); panelOn(); }
  power = p;
  if (p == AWAKE) applyBrightness();
  else if (p == DIMMED) gfx->setBrightness(BRIGHT_DIM);
  else panelOff();
}
static void wake() { lastActiveMs = millis(); setPower(AWAKE); }

// ---------------------------------------------------------------- wifi poller
static volatile bool netsDirty = false;  // the saved order changed: the loop saves it

// Scans and joins the strongest saved network in range. With none in range it tries the saved ones in
// turn (a hidden network never shows in a scan). Returns false when none was in range.
// WiFi.disconnect() does nothing while a join is still in progress (it only acts once connected), and
// a scan or a new join fails until that attempt ends, so stop it at the driver.
static void staStop() {
  esp_wifi_disconnect();
  vTaskDelay(pdMS_TO_TICKS(100));
}
static bool joinBestNet() {
  static int rr = 0;
  WiFi.setAutoReconnect(false);  // or the library starts the old join again mid-scan
  staStop();
  int n = WiFi.scanNetworks();
  if (n < 0) { vTaskDelay(pdMS_TO_TICKS(500)); n = WiFi.scanNetworks(); }
  WiFi.setAutoReconnect(true);
  xSemaphoreTake(cfgMtx, portMAX_DELAY);
  int best = -1, bestRssi = -1000;
  for (int k = 0; k < n; k++) {
    int i = findNet(WiFi.SSID(k));
    if (i >= 0 && WiFi.RSSI(k) > bestRssi) { best = i; bestRssi = WiFi.RSSI(k); }
  }
  bool found = best >= 0;
  if (!found && cfg.nNets) best = rr++ % cfg.nNets;
  String ssid, pass;
  if (best >= 0) { useNet(best); ssid = cfg.ssid; pass = cfg.pass; }
  xSemaphoreGive(cfgMtx);
  WiFi.scanDelete();
  Serial.printf("wifi: scan saw %d networks, joining %s (%s)\n", n, ssid.c_str(), found ? "in range" : "none in range, trying in turn");
  if (ssid.length()) WiFi.begin(ssid.c_str(), pass.c_str());
  return found;
}

static void wifiTask(void *) {
  uint32_t lastGet = 0, tryMs = 0, retryAfter = 12000;
  bool wasUp = false;
  for (;;) {
    if (!wifiWanted) {  // screen off on battery: radio off
      if (!wifiIsOff) { WiFi.disconnect(true); WiFi.mode(WIFI_OFF); wifiIsOff = true; }
      vTaskDelay(pdMS_TO_TICKS(100));
      continue;
    }
    if (wifiIsOff) { WiFi.mode(WIFI_STA); wifiIsOff = false; wifiReconf = true; }
    if (wifiReconf) {  // first try the network used last, without a scan
      wifiReconf = false;
      xSemaphoreTake(cfgMtx, portMAX_DELAY);
      if (cfg.ssid.isEmpty() && cfg.nNets) useNet(0);
      String ssid = cfg.ssid, pass = cfg.pass;
      xSemaphoreGive(cfgMtx);
      staStop();
      if (ssid.length()) WiFi.begin(ssid.c_str(), pass.c_str());
      lastGet = 0;
      tryMs = millis();
      retryAfter = 12000;
      wifiNoneInRange = false;
    }
    bool up = WiFi.status() == WL_CONNECTED;
    if (up) {
      tryMs = millis();  // after a drop, the driver gets 12 s to rejoin before we look elsewhere
      if (!wasUp) {
        wifiNoneInRange = false;
        xSemaphoreTake(cfgMtx, portMAX_DELAY);
        int i = findNet(cfg.ssid);
        if (i > 0) { netToFront(i); netsDirty = true; }
        xSemaphoreGive(cfgMtx);
      }
    } else if (!portalOn && cfg.nNets && millis() - tryMs > retryAfter) {
      bool found = joinBestNet();
      wifiNoneInRange = !found;
      retryAfter = found ? 12000 : 30000;
      tryMs = millis();
      lastGet = 0;
    }
    wasUp = up;
    if (up && (lastGet == 0 || millis() - lastGet > 10000)) {
      lastGet = millis();
      xSemaphoreTake(cfgMtx, portMAX_DELAY);
      String url = cfg.url;
      xSemaphoreGive(cfgMtx);
      if (url.length()) {
        HTTPClient http;
        http.setTimeout(5000);
        if (http.begin(url) && http.GET() == 200) applyJson(http.getString().c_str(), 2);
        http.end();
      }
    }
    vTaskDelay(pdMS_TO_TICKS(500));
  }
}

// ---------------------------------------------------------------- voice transport
static volatile bool vUpFailed = false;
static char vUpErr[48];

// USB is the transport while the bridge has been talking over it recently.
static bool useSerial() { return dataSrc == 1 && lastDataMs && millis() - lastDataMs < 60000; }
static bool bridgeUrl(const char *path, uint32_t id, String &out, const char *sarg = nullptr) {
  xSemaphoreTake(cfgMtx, portMAX_DELAY);
  String u = cfg.url;
  xSemaphoreGive(cfgMtx);
  int i = u.indexOf("/state");
  if (i < 0) return false;
  out = u.substring(0, i) + path + u.substring(i + 6);
  if (id) out += "&id=" + String(id);
  if (sarg) out += String("&id=") + sarg;
  return true;
}

// Serial uploads run inline on the main loop: written from another task, HWCDC lost ~1% of the bytes
// (a 10 s dump from the loop arrives intact). Wi-Fi uploads use HTTP from a task.
static volatile bool serialUploadPending = false;
static const size_t UP_CHUNK = 1024;
static void sendChunk(uint32_t seq) {
  size_t bytes = micSamples() * 2, o = (size_t)seq * UP_CHUNK;
  if (o >= bytes) return;
  const uint8_t *d = (const uint8_t *)micData() + o;
  size_t n = min(UP_CHUNK, bytes - o);
  uint32_t h = 0x811c9dc5;
  for (size_t i = 0; i < n; i++) { h ^= d[i]; h *= 0x01000193; }
  Serial.printf("@@C %lu %u %08lx\n", (unsigned long)seq, (unsigned)n, (unsigned long)h);
  Serial.write(d, n);
}
static uint32_t upChunks() { return (micSamples() * 2 + UP_CHUNK - 1) / UP_CHUNK; }

// The bridge checks every chunk and asks again ("@@RESEND ...") for any that were damaged.
static void uploadSerialInline() {
  if (voiceTo[0]) Serial.printf("@@VOICE %u %s\n", (unsigned)(micSamples() * 2), voiceTo);
  else Serial.printf("@@VOICE %u\n", (unsigned)(micSamples() * 2));
  for (uint32_t i = 0; i < upChunks(); i++) sendChunk(i);
  Serial.printf("@@END %lu\n", (unsigned long)upChunks());
}
static void resendChunks(const String &list) {
  int i = 0;
  while (i < (int)list.length()) {
    while (i < (int)list.length() && list[i] == ' ') i++;
    int j = i;
    while (j < (int)list.length() && list[j] != ' ') j++;
    if (j > i) sendChunk(list.substring(i, j).toInt());
    i = j;
  }
  Serial.printf("@@END %lu\n", (unsigned long)upChunks());
}

static void voiceUploadTask(void *);
static void startVoiceUpload() {
  if (useSerial()) serialUploadPending = true;  // done by the loop after this frame is drawn
  else xTaskCreatePinnedToCore(voiceUploadTask, "vup", 6144, nullptr, 1, nullptr, 0);
}

static void voiceUploadTask(void *) {
  size_t bytes = micSamples() * 2;
  const uint8_t *d = (const uint8_t *)micData();
  String url;
  // Woken from sleep to talk: the radio may still be reconnecting.
  for (int i = 0; i < 100 && WiFi.status() != WL_CONNECTED; i++) vTaskDelay(pdMS_TO_TICKS(100));
  if (WiFi.status() == WL_CONNECTED && bridgeUrl("/voice", 0, url)) {
    if (voiceTo[0]) url += String("&to=") + voiceTo;
    HTTPClient http;
    http.setTimeout(25000);
    if (http.begin(url)) {
      int code = http.POST((uint8_t *)d, bytes);
      if (code == 200) applyJson(http.getString().c_str(), 2);
      else { snprintf(vUpErr, sizeof vUpErr, "upload failed (%d)", code); vUpFailed = true; }
      http.end();
    } else { snprintf(vUpErr, sizeof vUpErr, "bad bridge URL"); vUpFailed = true; }
  } else {
    snprintf(vUpErr, sizeof vUpErr, "no link to bridge"); vUpFailed = true;
  }
  vTaskDelete(nullptr);
}

struct CtlJob { char kind[8]; uint32_t id; char arg[68]; };
static void voiceCtlTask(void *arg) {
  CtlJob job = *(CtlJob *)arg;
  delete (CtlJob *)arg;
  String url;
  bool isTarget = !strcmp(job.kind, "TARGET");
  if (useSerial()) {
    if (isTarget) Serial.printf("@@TARGET %s\n", job.arg);
    else Serial.printf("@@%s %lu\n", job.kind, (unsigned long)job.id);
  } else if (WiFi.status() == WL_CONNECTED &&
             bridgeUrl(isTarget ? "/voice/target" : !strcmp(job.kind, "SEND") ? "/voice/send" : "/voice/cancel", isTarget ? 0 : job.id, url, isTarget ? job.arg : nullptr)) {
    if (!strcmp(job.kind, "SEND") && job.arg[0]) url += String("&mode=") + job.arg;
    HTTPClient http;
    http.setTimeout(15000);
    if (http.begin(url) && http.GET() == 200) applyJson(http.getString().c_str(), 2);
    http.end();
  }
  vTaskDelete(nullptr);
}
// Always called from the main loop: over USB the line is written right here (writes from other tasks
// lost bytes); over Wi-Fi a small task does the HTTP request.
static void voiceCtl(const char *kind, uint32_t id, const char *arg = "") {
  if (useSerial()) {
    if (!strcmp(kind, "TARGET")) Serial.printf("@@TARGET %s\n", arg);
    else if (arg && *arg) Serial.printf("@@%s %lu %s\n", kind, (unsigned long)id, arg);
    else Serial.printf("@@%s %lu\n", kind, (unsigned long)id);
    return;
  }
  CtlJob *j = new CtlJob;
  strlcpy(j->kind, kind, sizeof j->kind);
  j->id = id;
  strlcpy(j->arg, arg, sizeof j->arg);
  xTaskCreate(voiceCtlTask, "vctl", 6144, j, 1, nullptr);
}

// Chat detail: over USB the bridge answers "@@DETAIL <id>" with a {"detail": ...} line; over Wi-Fi a
// small task GETs /thread. The detail view asks again every few seconds while it is open.
static uint32_t detReqMs = 0;
static volatile bool detBusy = false;
static void detailTask(void *) {
  char id[64];
  strlcpy(id, detId, sizeof id);
  String url;
  if (WiFi.status() == WL_CONNECTED && bridgeUrl("/thread", 0, url, id)) {
    HTTPClient http;
    http.setTimeout(20000);
    if (http.begin(url) && http.GET() == 200) applyJson(http.getString().c_str(), 2);
    http.end();
  }
  detBusy = false;
  vTaskDelete(nullptr);
}
static void requestDetail() {
  detReqMs = millis();
  if (!detId[0]) return;
  if (useSerial()) { Serial.printf("@@DETAIL %s\n", detId); return; }
  if (detBusy || WiFi.status() != WL_CONNECTED) return;
  detBusy = true;
  if (xTaskCreate(detailTask, "det", 8192, nullptr, 1, nullptr) != pdPASS) detBusy = false;
}

// ---- chat picker: choose which T3 chat voice messages go to
static const int PICK_X = 83, PICK_W = 300, PICK_H = 34, PICK_Y0 = 62, PICK_PITCH = 40, PICK_ROWS = 7;
static const int PICK_FIXED = 2;  // "latest", "new chat"
static int pickCount() { int n; portENTER_CRITICAL(&dataMux); n = data.nThr + PICK_FIXED; portEXIT_CRITICAL(&dataMux); return n; }
static int maxPickScroll() { int m = pickCount() - PICK_ROWS; return m > 0 ? m : 0; }

static void drawThreads(const Data &d) {
  pt("SEND TO", CX, 34, 2, P_WHITE);
  int total = d.nThr + PICK_FIXED;
  for (int r = 0; r < PICK_ROWS; r++) {
    int idx = thrScroll + r;
    if (idx >= total) break;
    int y = PICK_Y0 + r * PICK_PITCH;
    const Data::Thr *th = idx >= PICK_FIXED ? &d.thr[idx - PICK_FIXED] : nullptr;
    bool selected = idx == 0 ? !strcmp(d.target, "latest") : idx == 1 ? !strcmp(d.target, "new") : !strcmp(d.target, th->id);
    cv->fillRect(PICK_X, y, PICK_W, PICK_H, P_TRACK);
    cv->fillRect(PICK_X, y, 4, PICK_H, selected ? P_GREEN : idx == 1 ? P_BLUE : P_DIM);
    char t[80];
    if (idx == 0) snprintf(t, sizeof t, "Latest chat (auto)");
    else if (idx == 1) snprintf(t, sizeof t, "+ 新しいチャット (No project)");
    else fitLine(th->title[0] ? th->title : "(untitled)", PICK_W - 74, t, sizeof t);
    jt(t, PICK_X + 14, y + 10, selected ? P_WHITE : P_DIM);
    if (th && th->run) jt("作業中", PICK_X + PICK_W - 52, y + 10, P_ORANGE);  // working right now
  }
  if (total > PICK_ROWS) {  // scroll bar
    int th = PICK_ROWS * PICK_PITCH - 6;
    cv->fillRect(PICK_X + PICK_W + 8, PICK_Y0, 4, th, P_TRACK);
    int h = th * PICK_ROWS / total;
    if (h < 10) h = 10;
    cv->fillRect(PICK_X + PICK_W + 8, PICK_Y0 + (th - h) * thrScroll / maxPickScroll(), 4, h, P_DIM);
  }
  pt("tap to choose", CX, 392, 2, P_DIM);
}

static void pickTap(int x, int y) {
  if (x < PICK_X || x > PICK_X + PICK_W) return;
  int row = (y - PICK_Y0) / PICK_PITCH;
  if (y < PICK_Y0 || row >= PICK_ROWS || (y - PICK_Y0) % PICK_PITCH > PICK_H) return;
  int idx = thrScroll + row;
  char id[68];
  portENTER_CRITICAL(&dataMux);
  if (idx <= 0) strlcpy(id, "latest", sizeof id);
  else if (idx == 1) strlcpy(id, "new", sizeof id);
  else if (idx - PICK_FIXED < data.nThr) strlcpy(id, data.thr[idx - PICK_FIXED].id, sizeof id);
  else id[0] = 0;
  if (id[0]) strlcpy(data.target, id, sizeof data.target);  // show the choice at once
  portEXIT_CRITICAL(&dataMux);
  if (!id[0]) return;
  voiceCtl("TARGET", 0, id);
  screen = threadsReturn;
  dirty = true;
}

// ---- chat list (swipe in from the right) -> one chat's recent messages
static int listScroll = 0, prScroll = 0;
static int maxScroll(int n, int rows) { return n > rows ? n - rows : 0; }
static void drawScrollBar(int x, int y0, int h, int scroll, int total, int rows) {
  if (total <= rows) return;
  cv->fillRect(x, y0, 4, h, P_TRACK);
  int bh = h * rows / total;
  if (bh < 10) bh = 10;
  cv->fillRect(x, y0 + (h - bh) * scroll / maxScroll(total, rows), 4, bh, P_DIM);
}
static bool runningSt(const char *s) {
  return !strcmp(s, "running") || !strcmp(s, "preparing") || !strcmp(s, "queued") || !strcmp(s, "starting") || !strcmp(s, "waiting");
}

static void drawChatList(const Data &d) {
  pt("CHATS", CX, 34, 2, P_WHITE);
  if (!d.nThr) { pt(linkFresh() ? "no chats" : "no link", CX, CY - 7, 2, P_DIM); return; }
  for (int r = 0; r < PICK_ROWS; r++) {
    int idx = listScroll + r;
    if (idx >= d.nThr) break;
    const Data::Thr &th = d.thr[idx];
    int y = PICK_Y0 + r * PICK_PITCH;
    cv->fillRect(PICK_X, y, PICK_W, PICK_H, P_TRACK);
    cv->fillRect(PICK_X, y, 4, PICK_H, th.run ? P_ORANGE : P_DIM);
    char t[160];
    fitLine(th.title[0] ? th.title : "(untitled)", PICK_W - (th.run ? 74 : 24), t, sizeof t);
    jt(t, PICK_X + 14, y + 10, P_WHITE);
    if (th.run) jt("作業中", PICK_X + PICK_W - 52, y + 10, P_ORANGE);
  }
  drawScrollBar(PICK_X + PICK_W + 8, PICK_Y0, PICK_ROWS * PICK_PITCH - 6, listScroll, d.nThr, PICK_ROWS);
  pt("tap to open", CX, 392, 2, P_DIM);
}

static const int D_X = 93, D_W = 276, D_Y = 84, D_VISIBLE = 12, D_MAXL = 200;
static Detail detShown;  // the copy being drawn (loop only)
static uint32_t detShownVer = 0;
static char detTitleHint[112] = "";  // from the list, until the detail arrives
static int dStart[D_MAXL], dLen[D_MAXL];
static uint8_t dKind[D_MAXL];  // 0 agent, 1 user, 2 gap between messages
static int dN = 0, dScroll = 0;
static int maxDetScroll() { return maxScroll(dN, D_VISIBLE); }

static void wrapDetail() {
  bool atEnd = dN == 0 || dScroll >= maxDetScroll();  // follow new messages unless scrolled back
  int n = 0;
  for (int i = 0; i < detShown.n && n < D_MAXL - 1; i++) {
    if (n) { dStart[n] = 0; dLen[n] = 0; dKind[n] = 2; n++; }
    int k = wrapText(detShown.text + detShown.off[i], D_W, dStart + n, dLen + n, D_MAXL - n);
    for (int j = 0; j < k; j++) { dStart[n + j] += detShown.off[i]; dKind[n + j] = detShown.user[i]; }
    n += k;
  }
  dN = n;
  if (atEnd || dScroll > maxDetScroll()) dScroll = maxDetScroll();
}

static void openDetail(const char *id, const char *title) {
  strlcpy(detId, id, sizeof detId);
  u8cpy(detTitleHint, title, sizeof detTitleHint);
  detShown.id[0] = 0;
  detShownVer = detVersion - 1;  // pick up a cached copy of this chat at once
  dN = 0;
  dScroll = 0;
  screen = DETAIL;
  dirty = true;
  requestDetail();
}

static void chatListTap(int x, int y) {
  if (x < PICK_X || x > PICK_X + PICK_W) return;
  int row = (y - PICK_Y0) / PICK_PITCH;
  if (y < PICK_Y0 || row >= PICK_ROWS || (y - PICK_Y0) % PICK_PITCH > PICK_H) return;
  int idx = listScroll + row;
  char id[64], title[112];
  portENTER_CRITICAL(&dataMux);
  bool ok = idx < data.nThr;
  if (ok) { strlcpy(id, data.thr[idx].id, sizeof id); strlcpy(title, data.thr[idx].title, sizeof title); }
  portEXIT_CRITICAL(&dataMux);
  if (ok) openDetail(id, title);
}

static void drawDetail() {
  bool have = detShown.id[0] && !strcmp(detShown.id, detId);
  const char *title = have && detShown.title[0] ? detShown.title : detTitleHint;
  bool run = have && runningSt(detShown.st), failed = have && !strcmp(detShown.st, "failed");
  char t[200];
  fitLine(title[0] ? title : "(untitled)", (run || failed) ? D_W - 52 : D_W, t, sizeof t);
  jt(t, D_X, 50, P_WHITE);
  if (run) jt("作業中", D_X + D_W - 44, 50, P_ORANGE);
  else if (failed) jt("失敗", D_X + D_W - 30, 50, P_RED);
  cv->drawFastHLine(D_X, 74, D_W, P_TRACK);
  if (!have) { pt("loading...", CX, CY - 7, 2, P_DIM); return; }
  if (detShown.err[0]) { fitLine(detShown.err, D_W, t, sizeof t); jt(t, D_X, CY - 10, P_RED); return; }
  if (!dN) { pt("no messages", CX, CY - 7, 2, P_DIM); return; }
  static const uint16_t P_USER = RGB565(236, 196, 170);
  for (int r = 0; r < D_VISIBLE; r++) {
    int li = dScroll + r;
    if (li >= dN) break;
    if (dKind[li] == 2) continue;
    int y = D_Y + r * JP_LINE_H;
    char line[160];
    int l = dLen[li] < 159 ? dLen[li] : 159;
    memcpy(line, detShown.text + dStart[li], l);
    line[l] = 0;
    if (dKind[li] == 1) cv->fillRect(D_X - 8, y + 3, 3, 15, P_ORANGE);  // your messages
    jt(line, D_X, y, dKind[li] == 1 ? P_USER : P_WHITE);
  }
  drawScrollBar(D_X + D_W + 6, D_Y, D_VISIBLE * JP_LINE_H, dScroll, dN, D_VISIBLE);
  if (!pttHeld) jtc("下ボタン長押しでこのチャットに話す", CX, 350, P_DIM);
}

// ---- open pull requests (swipe in from the left)
static const int PR_Y0 = 62, PR_PITCH = 52, PR_H = 46, PR_ROWS = 6;
static void drawPrs(const Data &d) {
  pt("PULL REQUESTS", CX, 34, 2, P_WHITE);
  if (!d.nPr) { pt(linkFresh() ? "no open PRs" : "no link", CX, CY - 7, 2, P_DIM); return; }
  for (int r = 0; r < PR_ROWS; r++) {
    int idx = prScroll + r;
    if (idx >= d.nPr) break;
    const Data::Pr &p = d.prs[idx];
    int y = PR_Y0 + r * PR_PITCH;
    const char *word = p.conflict ? "conflict" : !strcmp(p.chk, "failing") ? "CI fail" : !strcmp(p.chk, "pending") ? "CI ..." : !strcmp(p.chk, "passing") ? "CI ok" : !strcmp(p.chk, "draft") ? "draft" : "";
    uint16_t c = p.conflict || !strcmp(p.chk, "failing") ? P_RED : !strcmp(p.chk, "pending") ? P_YELLOW : !strcmp(p.chk, "passing") ? P_GREEN : P_DIM;
    cv->fillRect(PICK_X, y, PICK_W, PR_H, P_TRACK);
    cv->fillRect(PICK_X, y, 4, PR_H, c);
    char t[200], m[48];
    fitLine(p.title, PICK_W - 24, t, sizeof t);
    jt(t, PICK_X + 14, y + 4, P_WHITE);
    snprintf(m, sizeof m, "%s #%u%s", p.repo, (unsigned)p.num, p.review ? "  review" : "");
    fitLine(m, PICK_W - 90, t, sizeof t);
    jt(t, PICK_X + 14, y + 25, P_DIM);
    if (word[0]) jt(word, PICK_X + PICK_W - 68, y + 25, c);
  }
  drawScrollBar(PICK_X + PICK_W + 8, PR_Y0, PR_ROWS * PR_PITCH - 6, prScroll, d.nPr, PR_ROWS);
}

// ---------------------------------------------------------------- main
// ---------------------------------------------------------------- crash report
// Why the chip last restarted, plus the panic's task and backtrace from the core dump in flash
// (decode with: xtensa-esp32s3-elf-addr2line -pfiaC -e .pio/build/amoled175/firmware.elf <addrs>).
static void printCrash() {
  static const char *R[] = {"unknown", "power-on", "ext", "sw", "panic", "int-wdt", "task-wdt", "wdt", "deepsleep", "brownout", "sdio", "usb", "jtag", "efuse", "pwr-glitch", "cpu-lockup"};
  int r = (int)esp_reset_reason();
  Serial.printf("@@CRASH reset=%s\n", r < (int)(sizeof R / sizeof *R) ? R[r] : "?");
  esp_core_dump_summary_t *s = (esp_core_dump_summary_t *)malloc(sizeof(esp_core_dump_summary_t));
  if (s && esp_core_dump_get_summary(s) == ESP_OK) {
    Serial.printf("@@CRASH task=%s pc=0x%08lx cause=%lu vaddr=0x%08lx bt=", s->exc_task, (unsigned long)s->exc_pc,
                  (unsigned long)s->ex_info.exc_cause, (unsigned long)s->ex_info.exc_vaddr);
    for (int i = 0; i < (int)s->exc_bt_info.depth; i++) Serial.printf("0x%08lx ", (unsigned long)s->exc_bt_info.bt[i]);
    Serial.printf("%s\n", s->exc_bt_info.corrupted ? "(corrupted)" : "");
  } else Serial.println("@@CRASH no core dump");
  free(s);
}

void setup() {
  Serial.setRxBufferSize(16384);  // JSON lines arrive while a frame is being drawn
  Serial.begin(115200);
  printCrash();
  cfgMtx = xSemaphoreCreateMutex();
  loadCfg();
  pinMode(BOOT_PIN, INPUT_PULLUP);
  Wire.begin(IIC_SDA, IIC_SCL);
  Wire.setClock(400000);
  pmuOk = pmu.begin(Wire, AXP2101_SLAVE_ADDRESS, IIC_SDA, IIC_SCL);
  if (pmuOk) {
    pmu.disableIRQ(XPOWERS_AXP2101_ALL_IRQ);
    pmu.enableBattVoltageMeasure();
    pmu.enableVbusVoltageMeasure();
    pmu.setIrqLevelTime(XPOWERS_AXP2101_IRQ_TIME_1S);  // long press = 1 s (power-off stays at 6 s)
    pmu.clearIrqStatus();
    pmu.enableIRQ(XPOWERS_AXP2101_PKEY_SHORT_IRQ | XPOWERS_AXP2101_PKEY_LONG_IRQ | XPOWERS_AXP2101_PKEY_POSITIVE_IRQ | XPOWERS_AXP2101_PKEY_NEGATIVE_IRQ);
  } else Serial.println("PMU not found");

  Serial.printf("mic: %s\n", micBegin() ? "ok" : "FAILED");
  if (!gfx->begin()) Serial.println("gfx begin failed");
  applyBrightness();
  cv = new Arduino_Canvas(W, H, gfx, 0, 0);
  cv->begin(GFX_SKIP_OUTPUT_BEGIN);
  cv->setTextWrap(false);  // long text must never wrap back over other elements
  bg = cv->getFramebuffer();
  // internal RAM: the pet is composed and pushed every frame (PSRAM made that ~25 ms)
  petStrip = (uint16_t *)heap_caps_malloc(PET_RW * PET_STRIP * 2, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!petStrip) petStrip = (uint16_t *)ps_malloc(PET_RW * PET_STRIP * 2);
  petBg = (uint16_t *)ps_malloc(PET_RW * PET_RH * 2);
  shown = (uint16_t *)ps_malloc(W * H * 2);
  bandBuf = (uint16_t *)malloc(W * 8 * 2);  // internal RAM: pushed with DMA
  pageA = (uint16_t *)ps_malloc(W * H * 2);  // page slides (pageA mirrors the panel)
  pageB = (uint16_t *)ps_malloc(W * H * 2);
  if (!pageA || !pageB) { free(pageA); free(pageB); pageA = pageB = nullptr; }
  // Only the glass is ever converted into a page, but a sideways slide shows the neighbour page's
  // corners inside the glass: they must be black, not what PSRAM held before a soft reset.
  else { memset(pageA, 0, W * H * 2); memset(pageB, 0, W * H * 2); }
  initRows();

  touch.setPins(TP_RESET, TP_INT);
  if (!touch.begin(Wire, CST92XX_SLAVE_ADDRESS, IIC_SDA, IIC_SCL)) Serial.println("touch init failed");
  touch.setMaxCoordinates(W, H);
  touch.setMirrorXY(true, true);

  petInit(cfg.pet);
  Serial.printf("pet: %s (%u in pack)\n", pet.ok ? pet.name : "missing (flash firmware/data/pet.bin to the 'pet' partition)", (unsigned)petCount);
  lastActiveMs = millis();
  WiFi.mode(WIFI_STA);
  xTaskCreatePinnedToCore(wifiTask, "wifi", 8192, nullptr, 1, nullptr, 0);
}

static void goHome() { screen = HOME; dirty = true; }
// The voice flow is over: back to where it started (a chat's detail view shows the new message).
static void endVoice() {
  vs = V_NONE;
  screen = voiceReturn == DETAIL && detId[0] ? DETAIL : HOME;
  voiceReturn = HOME;
  voiceTo[0] = 0;
  dirty = true;
  if (screen == DETAIL) detReqMs = 0;
}

// Swipes that start at the screen edge. Home: top -> settings, right -> chats, left -> pull requests,
// bottom -> usage bars. The opposite edge leads back. dir: 1 from the top, 2 from the right, 3 from the
// left, 4 from the bottom.
static Screen edgeTarget(int dir) {
  switch (screen) {
    case HOME: return dir == 1 ? SETTINGS : dir == 2 ? TLIST : dir == 3 ? PRS : dir == 4 ? BARS : HOME;
    case BARS: return dir == 1 ? HOME : dir == 2 ? TLIST : dir == 3 ? PRS : BARS;
    case TLIST: return dir == 3 ? HOME : TLIST;
    case DETAIL: return dir == 3 ? TLIST : DETAIL;
    case PRS: return dir == 2 ? HOME : PRS;
    case SETTINGS: return dir == 4 ? HOME : SETTINGS;
    default: return screen;
  }
}
static void prepareScreen(Screen to) {  // a screen entered by a swipe starts at its top
  if (to == TLIST && screen != DETAIL) listScroll = 0;
  if (to == PRS) prScroll = 0;
  if (to == BARS && screen != BARS) usagePage = 0;
}

// ---- finger-driven page slides (like iOS). Both pages are rendered once into PSRAM, already
// byte-swapped for the panel; each frame only copies the visible circle out of them at an offset and
// DMAs it, so the page can follow the finger.
static uint32_t perfCapUs = 0, perfRenderUs = 0;
static void addPet(uint16_t *page) {  // the pet is drawn straight to the panel, not into the layer
  if (!pet.ok || screen != HOME) return;
  composePet(true, page + PET_Y * W + PET_X, W, 0, PET_RH);
}

// One row [x0, x0 + w) of the slide frame where page A has moved by px.
static void slideRow(int r, int x0, int w, int px, uint16_t *out) {
  int L = slide.axis ? H : W;
  int offA = px * slide.sign, offB = offA - L * slide.sign;
  if (slide.axis) {
    int ra = r - offA;
    const uint16_t *src = ra >= 0 && ra < H ? pageA + ra * W : pageB + (r - offB) * W;
    memcpy(out, src + x0, w * 2);
    return;
  }
  int x1 = x0 + w;
  int a0 = max(x0, offA), a1 = min(x1, offA + W);  // page A covers [offA, offA + W)
  if (a1 > a0) memcpy(out + (a0 - x0), pageA + r * W + (a0 - offA), (a1 - a0) * 2);
  int b0 = max(x0, offB), b1 = min(x1, offB + W);
  if (b1 > b0) memcpy(out + (b0 - x0), pageB + r * W + (b0 - offB), (b1 - b0) * 2);
}

// Send a frame in 8-row bands, each as wide as its widest row inside the glass (the corners outside
// the round glass are never sent; the band's row nearest the centre is its widest).
static void pushSlideFrame(int px) {
  for (int y = 0; y < H; y += 8) {
    int y1 = y + 8 < H ? y + 8 : H;
    int yc = CY < y ? y : CY >= y1 ? y1 - 1 : CY;
    int x0 = rowX0[yc], w = rowX1[yc] - x0;
    if (w <= 0) continue;
    for (int r = y; r < y1; r++) slideRow(r, x0, w, px, bandBuf + (r - y) * w);
    gfx->draw16bitBeRGBBitmap(x0, y, bandBuf, w, y1 - y);
  }
}
static void pushPage(const uint16_t *page) {
  for (int y = 0; y < H; y += 8) {
    int y1 = y + 8 < H ? y + 8 : H;
    int yc = CY < y ? y : CY >= y1 ? y1 - 1 : CY;
    int x0 = rowX0[yc], w = rowX1[yc] - x0;
    if (w <= 0) continue;
    for (int r = y; r < y1; r++) memcpy(bandBuf + (r - y) * w, page + r * W + x0, w * 2);
    gfx->draw16bitBeRGBBitmap(x0, y, bandBuf, w, y1 - y);
  }
}

// Render the page a swipe would pull in into pageB. Done when a finger lands near an edge, so the page
// is ready by the time the finger starts moving (rendering + converting takes ~60 ms).
static Screen preTo = HOME;
static bool preReady = false;
static void prerenderSlide(Screen to) {
  Screen from = screen;
  addPet(pageA);  // pageA mirrors the panel except the pet (drawn on its own): add it while bg is still ours
  prepareScreen(to);
  screen = to;
  uint32_t r0 = micros();
  renderLayer();
  perfRenderUs = micros() - r0;
  r0 = micros();
  toPanelOrder(pageB, bg);
  addPet(pageB);
  perfCapUs = micros() - r0;
  screen = from;
  preTo = to;
  preReady = true;
  dirty = true;  // bg now holds the other page: ours is redrawn once the finger lets go
}
static int edgeDirAt(int x, int y) {  // which edge a touch at (x, y) could pull from (0 = none)
  const int EDGE = 90;
  int best = 0, bestD = EDGE;
  int d[5] = {0, y, W - x, x, H - y};
  for (int k = 1; k <= 4; k++)
    if (d[k] < bestD && edgeTarget(k) != screen) { best = k; bestD = d[k]; }
  return best;
}

static bool beginSlide(int dir) {
  Screen to = edgeTarget(dir);
  if (to == screen || !pageA || !pageB) return false;
  if (!preReady || preTo != to) prerenderSlide(to);
  preReady = false;
  slide.from = screen;
  slide.to = to;
  slide.axis = dir == 1 || dir == 4;
  slide.sign = dir == 1 || dir == 3 ? 1 : -1;
  // bg still holds the pulled-in page's layer (nothing draws while preReady), finishSlide() needs it
  slide.on = true;
  slide.settling = false;
  slide.t = slide.v = 0;
  slide.shownPx = -1;
  slide.lastMs = millis();
  return true;
}

static void dragSlide(int travel) {  // finger travel along the slide axis since touch-down
  uint32_t now = millis();
  float t = constrain((float)(travel * slide.sign) / (slide.axis ? H : W), 0.0f, 1.0f);
  float dt = (now - slide.lastMs) / 1000.0f;
  if (dt > 0.004f) { slide.v = 0.5f * slide.v + 0.5f * (t - slide.t) / dt; slide.lastMs = now; }
  slide.t = t;
}

// Let go: finish when pulled past a third or flicked, otherwise spring back.
static void releaseSlide() {
  slide.settling = true;
  slide.commit = (slide.t > 0.35f && slide.v > -0.8f) || slide.v > 1.2f;
  slide.lastMs = millis();
}

// The panel now shows exactly one of the two pages: make the mirror and the diff cache say so, then
// let the normal redraw continue on top of it.
static void finishSlide() {
  slide.on = false;
  if (slide.commit) {
    uint16_t *t = pageA; pageA = pageB; pageB = t;  // the pulled-in page is what the panel shows
    if (shown) memcpy(shown, bg, W * H * 2);         // bg still holds its layer (rendered at the start)
    screen = slide.to;
  } else {
    screen = slide.from;  // the mirror and the diff cache never changed; bg is redrawn below
  }
  shownScreen = screen;
  forceFullFlush = false;
  dirty = true;
  if (screen == DETAIL) detReqMs = 0;
}

static void stepSlide() {
  uint32_t now = millis();
  if (slide.settling) {
    float goal = slide.commit ? 1.0f : 0.0f;
    float dt = (now - slide.lastMs) / 1000.0f;
    slide.lastMs = now;
    if (dt > 0.05f) dt = 0.05f;
    float gap = goal - slide.t;
    float step = gap * (1.0f - expf(-dt * 14.0f));  // ease out
    float minStep = 1.5f * dt;                      // ...but never slower than 1.5 screens/s
    if (fabsf(step) < minStep) step = gap > 0 ? minStep : -minStep;
    if (fabsf(step) >= fabsf(gap)) step = gap;
    slide.t += step;
  }
  int px = (int)lroundf(slide.t * (slide.axis ? H : W));
  if (px != slide.shownPx) { pushSlideFrame(px); slide.shownPx = px; }
  if (slide.settling && slide.t == (slide.commit ? 1.0f : 0.0f)) finishSlide();
}

static void scrollBy(int d) {
  if (screen == VOICE) { int v = vScroll + d; vScroll = v < 0 ? 0 : v > maxVoiceScroll() ? maxVoiceScroll() : v; }
  else if (screen == THREADS) { int v = thrScroll + d; thrScroll = v < 0 ? 0 : v > maxPickScroll() ? maxPickScroll() : v; }
  else if (screen == DETAIL) dScroll = constrain(dScroll + d, 0, maxDetScroll());
  else if (screen == TLIST || screen == PRS) {
    int n;
    portENTER_CRITICAL(&dataMux);
    n = screen == TLIST ? data.nThr : data.nPr;
    portEXIT_CRITICAL(&dataMux);
    int &sc = screen == TLIST ? listScroll : prScroll;
    sc = constrain(sc + d, 0, maxScroll(n, screen == TLIST ? PICK_ROWS : PR_ROWS));
  }
  dirty = true;
}

static void settingsTap(int x, int y) {
  if (x < SET_X || x > SET_X + SET_W) return;
  int row = (y - SET_Y0) / SET_PITCH;
  if (row < 0 || row >= SET_ROWS || (y - SET_Y0) % SET_PITCH > SET_H) return;
  switch (row) {
    case 0: startPortal(); screen = SETUP; break;
    case 1: cfg.sleep = (cfg.sleep + 1) % N_SLEEP; saveCfg(); break;
    case 2: cfg.bright = (cfg.bright + 1) % 3; saveCfg(); applyBrightness(); break;
    case 3: cfg.voiceAuto = !cfg.voiceAuto; saveCfg(); break;
    case 4: threadsReturn = SETTINGS; thrScroll = 0; screen = THREADS; break;
    case 5:  // next pet in the pack
      if (petCount > 1) {
        int i = petSelect((cfg.pet + 1) % petCount) ? (cfg.pet + 1) % petCount : 0;
        if (i == 0) petSelect(0);
        cfg.pet = i;
        saveCfg();
      }
      break;
    case 6:
      xSemaphoreTake(cfgMtx, portMAX_DELAY);
      while (cfg.nNets) removeNet(0);
      cfg.ssid = ""; cfg.pass = ""; cfg.url = "";
      xSemaphoreGive(cfgMtx);
      saveCfg();
      wifiReconf = true;
      break;
    case 7: goHome(); return;
  }
  dirty = true;
}

void loop() {
  static uint32_t lastVersion = ~0u, lastDrawMs = 0, lastTouchMs = 0, bootDownMs = 0;
  static bool touchDown = false, bootDown = false;
  static float lastAng = NAN, angAccum = 0;  // circular-swipe scrolling
  static String line;
  uint32_t now = millis();

  if (portalOn) {
    dns.processNextRequest();
    server.handleClient();
    int phones = WiFi.softAPgetStationNum();
    if (phones != portalPhones) { portalPhones = phones; dirty = true; }
  }
  if (netsDirty) { netsDirty = false; saveCfg(); }
  if (portalSavedMs && now - portalSavedMs > 2500) { stopPortal(); screen = SETTINGS; dirty = true; portalSavedMs = 0; }

  // USB serial feed (dev mode): one JSON object per line.
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n') {
      if (line.length() && line[0] == '{') applyJson(line.c_str(), 1);
      else if (line.startsWith("@@RESEND ")) resendChunks(line.substring(9));
      else if (line.startsWith("@@GO ")) {  // dev: "@@GO home|bars|settings|setup|tlist|prs|detail <chat id>"
        String a = line.substring(5);
        a.trim();
        wake();
        if (a.startsWith("detail ")) openDetail(a.substring(7).c_str(), "");
        else if (a == "setup") { startPortal(); screen = SETUP; dirty = true; }
        else {
          if (screen == SETUP) stopPortal();
          screen = a == "bars" ? BARS : a == "settings" ? SETTINGS : a == "tlist" ? TLIST : a == "prs" ? PRS : HOME;
          dirty = true;
        }
      } else if (line.startsWith("@@SHOT")) {  // dev: dump the static layer as raw RGB565 (no pet)
        Serial.printf("@@IMG %u %u\n", (unsigned)W, (unsigned)H);
        for (size_t o = 0; o < (size_t)W * H * 2; o += 4096) Serial.write((const uint8_t *)bg + o, min((size_t)4096, (size_t)W * H * 2 - o));
      }
      else if (line.startsWith("@@SLIDE ")) {  // dev: "@@SLIDE <dir>" plays a swipe and reports frame times
        wake();
        uint32_t t0 = micros();
        if (beginSlide(line.substring(8).toInt())) {
          uint32_t t1 = micros();
          int L = slide.axis ? H : W;
          for (int i = 1; i <= 20; i++) pushSlideFrame(L * i / 20);
          uint32_t t2 = micros();
          slide.t = 1; slide.commit = true; finishSlide();
          Serial.printf("slide: setup %lu us (render %lu, capture %lu), frame %lu us\n", (unsigned long)(t1 - t0), (unsigned long)perfRenderUs, (unsigned long)perfCapUs, (unsigned long)((t2 - t1) / 20));
        } else Serial.println("slide: no target");
      } else if (line.startsWith("@@SLIDESHOT ")) {  // dev: "@@SLIDESHOT <dir> <percent>": a mid-slide frame, big-endian
        int dir = 0, pc = 50;
        sscanf(line.c_str() + 12, "%d %d", &dir, &pc);
        wake();
        if (beginSlide(dir)) {
          int px = (slide.axis ? H : W) * pc / 100;
          uint16_t *img = shown;  // borrow the diff cache (a full redraw follows)
          for (int r = 0; r < H; r++) slideRow(r, 0, W, px, img + r * W);
          Serial.printf("@@IMGBE %u %u\n", (unsigned)W, (unsigned)H);
          for (size_t o = 0; o < (size_t)W * H * 2; o += 4096) Serial.write((const uint8_t *)img + o, min((size_t)4096, (size_t)W * H * 2 - o));
          slide.on = false; screen = slide.from; forceFullFlush = true; dirty = true;
        }
      }
      else if (line.startsWith("@@CRASH")) printCrash();
      else if (line.startsWith("@@NETADD ")) {  // dev: "@@NETADD <ssid>\t<pass>\t<url>" saves and joins it
        String a = line.substring(9);
        int t1 = a.indexOf('\t'), t2 = t1 < 0 ? -1 : a.indexOf('\t', t1 + 1);
        if (t1 > 0) {
          saveNet(a.substring(0, t1), a.substring(t1 + 1, t2 < 0 ? a.length() : t2), t2 < 0 ? String() : a.substring(t2 + 1));
          wifiReconf = true;
        }
      }
      else if (line.startsWith("@@NETDEL ")) {  // dev: "@@NETDEL <ssid>" forgets it
        xSemaphoreTake(cfgMtx, portMAX_DELAY);
        int i = findNet(line.substring(9));
        if (i >= 0) removeNet(i);
        if (i >= 0 && cfg.ssid == line.substring(9)) { cfg.ssid = ""; wifiReconf = true; }
        xSemaphoreGive(cfgMtx);
        if (i >= 0) saveCfg();
      }
      else if (line.startsWith("@@PORTAL")) Serial.printf("@@HTML %s\n@@ENDHTML\n", portalPage().c_str());  // dev: the setup page
      else if (line.startsWith("@@NETS")) {  // dev: saved networks (no passwords) and the one in use
        xSemaphoreTake(cfgMtx, portMAX_DELAY);
        for (int i = 0; i < cfg.nNets; i++) Serial.printf("net %d: %s url=%s pass=%s\n", i, cfg.nets[i].ssid.c_str(), cfg.nets[i].url.length() ? "yes" : "-", cfg.nets[i].pass.length() ? "yes" : "-");
        Serial.printf("net in use: %s, status %d, none in range %d\n", cfg.ssid.c_str(), (int)WiFi.status(), (int)wifiNoneInRange);
        xSemaphoreGive(cfgMtx);
      }
      else if (line.startsWith("@@PET ")) {  // dev: "@@PET <n>" shows pet n of the pack
        int i = line.substring(6).toInt();
        if (petSelect(i)) { cfg.pet = i; saveCfg(); } else petSelect(cfg.pet);
        forceFullFlush = true; dirty = true;
        Serial.printf("pet: %s\n", pet.name);
      }
      else if (line.startsWith("@@NAP ")) {  // dev: "@@NAP <s>": screen off and battery-style naps even on USB
        napUntilMs = millis() + line.substring(6).toInt() * 1000UL;
        napCount = napGpio = 0;
        setPower(SLEEP);
      }
      else if (line.startsWith("@@MEM")) Serial.printf("mem: internal %u (min %u, largest %u), psram %u, naps %lu (%lu by BOOT), wifi %d\n", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM), (unsigned long)napCount, (unsigned long)napGpio, (int)WiFi.status());
      else if (line.startsWith("@@PERF")) Serial.printf("perf: static %lu us (flush %lu us), pet %lu us\n", (unsigned long)perfStaticUs, (unsigned long)perfFlushUs, (unsigned long)perfPetUs);
      else if (line.startsWith("@@VREC ")) {  // dev: record N seconds from the mic, then run the voice flow
        int sec = constrain(line.substring(7).toInt(), 1, 55);
        micStart();
        delay(sec * 1000);
        micStop();
        portENTER_CRITICAL(&dataMux);
        vBaseId = data.vid;
        portEXIT_CRITICAL(&dataMux);
        wake(); vs = V_UP; vsMs = millis(); screen = VOICE; vUpFailed = false;
        startVoiceUpload();
      } else if (line.startsWith("@@VUP ")) {  // dev: "@@VUP <bytes>" + raw PCM -> run the voice flow as if recorded
        size_t n = line.substring(6).toInt();
        uint8_t *tmp = (uint8_t *)ps_malloc(n);
        size_t got = 0;
        uint32_t t0 = millis();
        while (tmp && got < n && millis() - t0 < 15000) { int c = Serial.read(); if (c >= 0) tmp[got++] = c; else delay(1); }
        if (tmp && got == n) {
          micLoad(tmp, n);
          portENTER_CRITICAL(&dataMux);
          vBaseId = data.vid;
          portEXIT_CRITICAL(&dataMux);
          wake(); vs = V_UP; vsMs = now; screen = VOICE; vUpFailed = false;
          startVoiceUpload();
        }
        free(tmp);
      } else if (line.startsWith("@@REG ")) {  // dev: write an ES7210 register, "@@REG 13 00"
        unsigned r = 0, v = 0;
        sscanf(line.c_str() + 6, "%x %x", &r, &v);
        micWriteReg(r, v);
      } else if (line.startsWith("@@MIC")) {  // dev: record N seconds, print stats, dump raw PCM
        int sec = constrain(line.substring(5).toInt(), 1, 10);
        micStart();
        delay(500);
        micProbe();
        delay(sec * 1000);
        micStop();
        size_t n = micSamples();
        const int16_t *d = micData();
        double sum = 0; int pk = 0;
        for (size_t i = 0; i < n; i++) { int v = abs(d[i]); sum += (double)d[i] * d[i]; if (v > pk) pk = v; }
        Serial.printf("mic: n=%u peak=%d rms=%.1f\n", (unsigned)n, pk, n ? sqrt(sum / n) : 0.0);
        micDebug();
        Serial.printf("@@PCM %u\n", (unsigned)(n * 2));
        for (size_t o = 0; o < n * 2; o += 4096) Serial.write((const uint8_t *)d + o, min((size_t)4096, n * 2 - o));
      }
      line = "";
    } else if (line.length() < 12288) line += c;
  }

  // Touch. First contact wakes. Home: pet = jump, the info lines at the bottom = next limit, elsewhere
  // the pet looks there. Swipes from an edge pull in another screen (see beginSlide). Lists scroll by a vertical
  // drag; the voice text and chat picker also by circling a finger around the edge (clockwise = down).
  // A short, still touch is a tap, handled on release.
  static int16_t tx[1], ty[1];
  static int zone = 0;  // 0 look, 2 pet
  static bool swiped = false;
  static int startX = 0, startY = 0, lastY = 0, gMode = 0;  // gMode: 1 circle (outer area), 2 vertical drag
  static float maxMove = 0, yAccum = 0;
  static bool tapValid = false;
  bool touching = false;
  if (!lowPower && now - lastTouchMs > 20) {
    lastTouchMs = now;
    touching = touch.getPoint(tx, ty, 1) > 0;
  } else touching = touchDown;  // between polls keep the previous state
  if (touching && now - lastTouchMs == 0) {
    if (!touchDown) {
      touchDown = true;
      bool wasAwake = (power == AWAKE);
      wake();
      zone = -1;
      startX = tx[0]; startY = ty[0]; lastY = ty[0]; maxMove = 0; yAccum = 0; lastAng = NAN; angAccum = 0; swiped = false;
      { float dx = tx[0] - CX, dy = ty[0] - CY; gMode = (screen == VOICE || screen == THREADS) && dx * dx + dy * dy > 150.0f * 150.0f ? 1 : 2; }
      tapValid = wasAwake;
      preReady = false;
      if (wasAwake && pageA) { int pd = edgeDirAt(tx[0], ty[0]); if (pd) prerenderSlide(edgeTarget(pd)); }
      if (wasAwake) {
        if (screen == HOME) {
          float dx = tx[0] - CX, dy = ty[0] - CY;
          if (fabsf(dx) < 75 && fabsf(dy) < 125) { zone = 2; playOnce(JUMP); }
          else zone = 0;
        } else if (screen == SETTINGS) settingsTap(tx[0], ty[0]);
        else if (screen == SETUP) { stopPortal(); screen = SETTINGS; dirty = true; }
        else if (screen == VOICE && vs == V_TEXT) {
          if (cfg.voiceAuto) { voiceCtl("CANCEL", vId); endVoice(); }
          else {
            float dx = tx[0] - CX, dy = ty[0] - CY;
            bool inBand = ty[0] >= BTN_Y - 4 && ty[0] <= BTN_Y + BTN_H + 4 && dx * dx + dy * dy < 215.0f * 215.0f;
            int hit = -1;  // 0 cancel, 1 send/queue, 2 steer
            if (inBand && vRun) { for (int b = 0; b < 3; b++) if (tx[0] >= BTN3_X[b] && tx[0] <= BTN3_X[b] + BTN3_W) hit = b; }
            else if (inBand) { if (tx[0] >= BTN_CANCEL_X && tx[0] <= BTN_CANCEL_X + BTN_W) hit = 0; else if (tx[0] >= BTN_SEND_X && tx[0] <= BTN_SEND_X + BTN_W) hit = 1; }
            if (hit == 0) { voiceCtl("CANCEL", vId); endVoice(); }
            else if (hit > 0) { voiceCtl("SEND", vId, !vRun ? "" : hit == 2 ? "steer" : "queue"); vs = V_SENDING; vsMs = now; dirty = true; }
          }
        }
      }
    }
    lastActiveMs = now;
    if (zone == 0 && screen == HOME) lookAt(tx[0], ty[0]);

    float mv = hypotf((float)(tx[0] - startX), (float)(ty[0] - startY));
    if (mv > maxMove) maxMove = mv;
    if (tapValid && !swiped && !slide.on) {
      int dx = tx[0] - startX, dy = ty[0] - startY, dir = 0;
      const int EDGE = 90, GO = 14;  // the page starts moving as soon as the finger clearly heads inwards
      if (startY < EDGE && dy > GO && dy > 2 * abs(dx)) dir = 1;
      else if (startX > W - EDGE && dx < -GO && -dx > 2 * abs(dy)) dir = 2;
      else if (startX < EDGE && dx > GO && dx > 2 * abs(dy)) dir = 3;
      else if (startY > H - EDGE && dy < -GO && -dy > 2 * abs(dx)) dir = 4;
      if (dir && beginSlide(dir)) { swiped = true; tapValid = false; zone = -1; }
    }
    if (slide.on && !slide.settling) dragSlide(slide.axis ? ty[0] - startY : tx[0] - startX);
    bool scrollable = (screen == VOICE && vs == V_TEXT && !cfg.voiceAuto) || screen == THREADS || screen == TLIST || screen == DETAIL || screen == PRS;
    if (scrollable && tapValid) {
      float dx = tx[0] - CX, dy = ty[0] - CY;
      if (gMode == 1 && dx * dx + dy * dy > 80.0f * 80.0f) {
        float a = atan2f(dx, -dy) * 180.0f / PI;
        if (!isnan(lastAng)) {
          float d = a - lastAng;
          if (d > 180) d -= 360;
          if (d < -180) d += 360;
          angAccum += d;
          const float DEG_PER_LINE = 9.0f;
          while (angAccum >= DEG_PER_LINE) { scrollBy(1); angAccum -= DEG_PER_LINE; }
          while (angAccum <= -DEG_PER_LINE) { scrollBy(-1); angAccum += DEG_PER_LINE; }
        }
        lastAng = a;
      } else if (gMode == 2) {
        yAccum += ty[0] - lastY;  // finger up = content up = scroll down
        const float PX_PER_LINE = 20.0f;
        while (yAccum <= -PX_PER_LINE) { scrollBy(1); yAccum += PX_PER_LINE; }
        while (yAccum >= PX_PER_LINE) { scrollBy(-1); yAccum -= PX_PER_LINE; }
      }
    }
    lastY = ty[0];
  } else if (!touching) {
    if (touchDown && tapValid && maxMove < 14) {  // a tap (released without moving)
      if (screen == THREADS) pickTap(startX, startY);
      else if (screen == TLIST) chatListTap(startX, startY);
      else if (screen == HOME && startY >= 378 && startY <= 452 && abs(startX - CX) < 150) { sel++; dirty = true; }  // info lines: next limit
      else if (screen == VOICE && vs == V_TEXT && !cfg.voiceAuto && startY >= 50 && startY <= 82 && startX >= V_TEXT_X && startX <= V_TEXT_X + V_TEXT_W) {
        threadsReturn = VOICE; thrScroll = 0; screen = THREADS; dirty = true;  // tap the title: change the chat
      }
    }
    if (slide.on && !slide.settling) releaseSlide();
    preReady = false;
    touchDown = false; lastAng = NAN; angAccum = 0; tapValid = false;
  }

  // BOOT button: short = next screen, hold = push-to-talk (voice capture is a TODO).
  bool boot = digitalRead(BOOT_PIN) == LOW;
  if (boot && !bootDown) { bootDown = true; bootDownMs = now; micPower(true); }  // warm up in case it becomes a hold
  { // the mic codec only runs around push-to-talk
    static uint32_t micBusyMs = 0;
    if (bootDown || micRecording()) micBusyMs = now;
    else if (micIsOn() && now - micBusyMs > 3000) micPower(false);
  }
  if (boot && bootDown && !pttHeld && vs == V_NONE && now - bootDownMs > 600) {
    wake();
    if (micStart()) {
      pttHeld = true;
      vs = V_REC;
      if (screen == DETAIL) { strlcpy(voiceTo, detId, sizeof voiceTo); voiceReturn = DETAIL; }
      else { voiceTo[0] = 0; voiceReturn = HOME; screen = HOME; }  // the orange ring lives on the home screen
      dirty = true;
    }
  }
  if (!boot && bootDown) {
    bootDown = false;
    if (pttHeld) {
      pttHeld = false;
      micStop();
      int peak = 0;
      { const int16_t *d = micData(); size_t n = micSamples(); for (size_t i = 0; i < n; i += 4) { int v = abs(d[i]); if (v > peak) peak = v; } }
      if (micSamples() < MIC_RATE * 4 / 10) { vs = V_NONE; }  // under 0.4 s: ignore
      else if (peak < 24) { strlcpy(vErr, "mic is silent", sizeof vErr); vs = V_ERR; vsMs = now; screen = VOICE; }
      else {
        portENTER_CRITICAL(&dataMux);
        vBaseId = data.vid;
        portEXIT_CRITICAL(&dataMux);
        vs = V_UP; vsMs = now; screen = VOICE; vUpFailed = false;
        startVoiceUpload();
      }
    }
    else if (vs == V_TEXT) {
      if (cfg.voiceAuto) { voiceCtl("CANCEL", vId); endVoice(); }
      else { voiceCtl("SEND", vId, vRun ? "queue" : ""); vs = V_SENDING; vsMs = now; }  // approve (a busy chat gets it queued)
    }
    else {
      bool wasAwake = (power == AWAKE);
      wake();
      if (wasAwake) {
        int n;
        portENTER_CRITICAL(&dataMux);
        n = data.n;
        portEXIT_CRITICAL(&dataMux);
        int pages = pageCount(n);
        if (screen == THREADS) { screen = threadsReturn; dirty = true; }
        else if (screen == DETAIL) screen = TLIST;
        else if (screen == HOME) { screen = BARS; usagePage = 0; }
        else if (screen == BARS && usagePage + 1 < pages) usagePage++;
        else { if (screen == SETUP) stopPortal(); screen = HOME; }
      }
    }
    dirty = true;
  }

  // PWR button: single press sleeps at once, holding (~1 s) opens settings. Asleep -> any press wakes
  // (a hold from sleep wakes into the home screen; the long-press event itself is ignored then).
  static uint32_t lastPwrPollMs = 0, pwrWokeMs = 0, pwrSleptMs = 0, pwrHoldStart = 0;
  static bool pwrHolding = false;
  if (now - lastPwrPollMs > 25) {
    lastPwrPollMs = now;
    PwrEvents e = pwrPoll();
    if (power == SLEEP) {
      if (e.any && now - pwrSleptMs > 400) { wake(); pwrWokeMs = now; dirty = true; }
    } else if (now - pwrWokeMs > 1200 && now - pwrSleptMs > 1200) {
      // Track the hold: the first key edge starts it, the next ends it (short press = both in one poll).
      if (e.pos != e.neg) { if (!pwrHolding) { pwrHolding = true; pwrHoldStart = now; } else pwrHolding = false; }
      else if (e.pos && e.neg) pwrHolding = false;
      if (e.longPress || e.shortPress || now - pwrHoldStart > 2500) pwrHolding = false;
      if (e.longPress) {
        wake();
        if (screen == SETTINGS || screen == SETUP) { if (screen == SETUP) stopPortal(); goHome(); }
        else { screen = SETTINGS; dirty = true; }
        pwrWokeMs = now;
      } else if (e.shortPress) {
        wake();
        if (screen == SETTINGS || screen == SETUP) { if (screen == SETUP) stopPortal(); goHome(); }
        else if (vs == V_TEXT) { voiceCtl("CANCEL", vId); endVoice(); }
        else { pwrSleptMs = now; setPower(SLEEP); }
      }
    }
  }

  {
    float hf = -1;
    if (pwrHolding && power != SLEEP && now - pwrHoldStart > 400) hf = fminf(1.0f, (now - pwrHoldStart - 400) / 600.0f);  // ring appears after 400 ms so a plain press stays quiet
    if (hf >= 0 || holdFrac >= 0) dirty = true;
    holdFrac = hf;
  }

  // Battery / USB power (cheap I2C reads). Plugging in USB or starting to charge plays a short effect.
  static uint32_t lastBatMs = 0;
  if (pmuOk && (lastBatMs == 0 || now - lastBatMs > 1000)) {
    lastBatMs = now ? now : 1;
    bool prevV = vbusIn, prevC = batCharging;
    batPresent = pmu.isBatteryConnect();
    batPct = batPresent ? pmu.getBatteryPercent() : 0;
    batCharging = pmu.isCharging();
    vbusIn = pmu.isVbusIn();
    static bool first = true;
    if (!first && ((vbusIn && !prevV) || (batCharging && !prevC))) { chargeAnimMs = now ? now : 1; wake(); playOnce(JUMP); }
    first = false;
  }
  uint32_t key = (batPresent << 0) | (batCharging << 1) | (vbusIn << 2) | (linkFresh() << 3) | ((uint32_t)dataSrc << 4) | ((uint32_t)(batPct & 0x7F) << 8);
  static uint32_t statusKey = 0;
  if (key != statusKey) { statusKey = key; dirty = true; }

  // Idle dimming / screen off (signed compare: wake() may stamp a newer time than this loop's `now`).
  if (offAfterMs() && screen != SETUP) {
    if (power == AWAKE && (int32_t)(now - lastActiveMs) > (int32_t)dimAfterMs()) setPower(DIMMED);
    if (power == DIMMED && (int32_t)(now - lastActiveMs) > (int32_t)offAfterMs()) setPower(SLEEP);
  }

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

  // Voice session progress (driven by what the bridge reports).
  if (vs == V_REC || pttHeld) lastActiveMs = now;  // never dim or sleep while recording
  if (vs != V_NONE && vs != V_REC) {
    lastActiveMs = now;  // keep the screen on while a voice message is in flight
    uint32_t dvid;
    char dst[12];
    bool needWrap = false;
    portENTER_CRITICAL(&dataMux);
    dvid = data.vid;
    strlcpy(dst, data.vst, sizeof dst);
    if (vs == V_TEXT && dvid == vId && (strcmp(vTo, data.vto) || vRun != data.vrun)) { strlcpy(vTo, data.vto, sizeof vTo); vRun = data.vrun; dirty = true; }
    if (dvid > vBaseId && (vs == V_UP || vs == V_TEXT || vs == V_SENDING)) {
      if (!strcmp(dst, "text") && vs != V_TEXT) { strlcpy(vText, data.vtext, sizeof vText); strlcpy(vTo, data.vto, sizeof vTo); vRun = data.vrun; vId = dvid; vs = V_TEXT; vsMs = now; needWrap = true; }
      else if (!strcmp(dst, "sending") && vs != V_SENDING) { vs = V_SENDING; vsMs = now; }
      else if (!strcmp(dst, "sent")) { vs = V_DONE; vsMs = now; }
      else if (!strcmp(dst, "cancelled")) { vs = V_NONE; }
      else if (!strcmp(dst, "error")) { strlcpy(vErr, data.verr, sizeof vErr); vs = V_ERR; vsMs = now; }
    }
    portEXIT_CRITICAL(&dataMux);
    if (needWrap) wrapVoiceText();  // measuring glyphs is slow: never inside the critical section
    if (vs == V_NONE) endVoice();
    if (vUpFailed && vs == V_UP) { vUpFailed = false; strlcpy(vErr, vUpErr, sizeof vErr); vs = V_ERR; vsMs = now; }
    if (vs == V_UP && now - vsMs > 60000) { strlcpy(vErr, "timed out", sizeof vErr); vs = V_ERR; vsMs = now; }
    if (vs == V_SENDING && now - vsMs > 15000) { strlcpy(vErr, "send timed out", sizeof vErr); vs = V_ERR; vsMs = now; }
    if (vs == V_TEXT && cfg.voiceAuto && now - vsMs >= VOICE_CONFIRM_MS) { voiceCtl("SEND", vId, vRun ? "queue" : ""); vs = V_SENDING; vsMs = now; }
    if (vs == V_DONE && now - vsMs > 2500) { endVoice(); }
    if (vs == V_ERR && now - vsMs > 3500) { endVoice(); }
    if (screen == VOICE && (vs != V_TEXT || cfg.voiceAuto)) dirty = true;  // animated states redraw continuously
  }

  // Detail view: show a new copy of the chat when it arrives, and keep asking while it is open.
  if (screen == DETAIL) {
    uint32_t dv = detVersion;
    if (dv != detShownVer) {
      detShownVer = dv;
      bool mine;
      portENTER_CRITICAL(&dataMux);
      mine = !strcmp(det.id, detId);
      if (mine) detShown = det;
      portEXIT_CRITICAL(&dataMux);
      if (mine) { wrapDetail(); dirty = true; }
    }
    if (power != SLEEP && (detReqMs == 0 || now - detReqMs > 4000)) requestDetail();
  }

  if (power == SLEEP) {
    bool napDev = napUntilMs && (int32_t)(napUntilMs - now) > 0;
    if (napUntilMs && !napDev) {
      napUntilMs = 0;
      wake();
      Serial.printf("nap: %lu naps, %lu by BOOT\n", (unsigned long)napCount, (unsigned long)napGpio, (int)WiFi.status());
    } else if ((!vbusIn || napDev) && vs == V_NONE && !bootDown && !pttHeld) {
      enterLowPower();
      if (wifiIsOff) { nap(); return; }
    }
    delay(30);
    return;
  }

  // Home gauge eases toward the selected limit's value (also plays on boot and when switching provider).
  float target = 0;
  {
    portENTER_CRITICAL(&dataMux);
    if (data.n > 0) { int i = sel % data.n; target = leftOf(data.items[i]); }
    portEXIT_CRITICAL(&dataMux);
  }
  if (target < 0) target = 0;
  bool animating = false;
  static uint32_t lastEaseMs = 0;
  float dt = lastEaseMs ? (now - lastEaseMs) / 1000.0f : 0.03f;
  lastEaseMs = now;
  if (dt > 0.1f) dt = 0.1f;
  if (fabsf(dispLeft - target) > 0.3f) {
    // ease-out: close ~92% of the gap per 0.25 s, never slower than 20 %/s at the end
    float step = (target - dispLeft) * (1.0f - expf(-dt * 10.0f));
    float minStep = 20.0f * dt;
    if (fabsf(step) < minStep) step = step < 0 ? -minStep : minStep;
    dispLeft += step;
    if (fabsf(dispLeft - target) < minStep) dispLeft = target;
    animating = true;
  } else dispLeft = target;
  bool charging = chargeAnimMs && now - chargeAnimMs < CHARGE_ANIM_MS;
  if (chargeAnimMs && !charging) { chargeAnimMs = 0; dirty = true; }

  bool frameDue = now - lastDrawMs > 30;
  if (screen == HOME && (animating || charging) && frameDue) dirty = true;
  static uint32_t pulseMs = 0;
  if (batCharging && (screen == HOME || screen == BARS) && now - pulseMs > 500) { pulseMs = now; dirty = true; }
  if (dataVersion != lastVersion || now - lastDrawMs > 60000 || lastDrawMs == 0) { lastVersion = dataVersion; dirty = true; }
  if (slide.on) {  // the slide owns the panel until it settles
    stepSlide();
    delay(1);
    return;
  }
  if (preReady) { delay(1); return; }  // a finger rests on an edge: bg holds the page it may pull in
  if (dirty && frameDue) {
    dirty = false;
    lastDrawMs = now ? now : 1;
    drawStatic();
  }
  if (serialUploadPending) {  // the "LISTENING..." frame is already on screen
    serialUploadPending = false;
    uploadSerialInline();
  }
  if (power == AWAKE) stepAnimation(now, act);  // dimmed: the pet holds still
  delay(5);
}
