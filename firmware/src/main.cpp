// Tama3code: Codex-pet companion for the Waveshare ESP32-S3-Touch-AMOLED-1.75.
// Shows AI usage limits, chats, and PRs synced from trine over BLE (or USB serial in dev).
#include <Arduino.h>
#include <ArduinoJson.h>
#include <Wire.h>
#include <esp_partition.h>
#include "miniz.h"  // the ROM's inflate (pet frames)

#include "Arduino_GFX_Library.h"
#include "TouchDrvCSTXXX.hpp"
#include "adpcm.h"
#include "battery.h"
#include "ble_link.h"
#include "ble_ota.h"
#include "glass_fx.h"
#include "mic.h"
#include "pin_config.h"

#include <U8g2lib.h>
#include <Preferences.h>
#include "esp_core_dump.h"
#include "esp_sleep.h"
#include "driver/gpio.h"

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
static volatile uint8_t dataSrc = 0;  // 1 = USB serial, 2 = BLE (GlassCode)
static bool batPresent = false, batCharging = false, vbusIn = false;
static int batPct = 0;
static BatteryMonitor battMon;

static bool linkFresh() {
  if (!lastDataMs) return false;
  uint32_t age = millis() - lastDataMs;
  if (dataSrc == 2) return bleIsConnected() && age < 45000;
  return age < 15000;
}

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
  char vpartial[512] = "";  // tentative trailing words while speaking live
  char vto[64] = "";
  char verr[64] = "";
  uint8_t vrun = 0;  // the chosen chat is working right now (steer / queue choice)
  struct Thr { char id[64]; char title[112]; char env[16]; char proj[24]; char st[10]; char age[10]; uint8_t run; } thr[16];
  uint8_t nThr = 0;
  char target[64] = "bot";  // chosen chat id on the bridge, "bot", "bot:<slug>", "latest", or "new"
  char targetName[40] = "Bot";
  char model[64] = "auto";
  char modelName[32] = "Auto";
  struct Mdl { char id[64]; char label[28]; int8_t rem; } models[12];
  uint8_t nMdl = 0;
  struct Pr { char repo[24]; uint16_t num; char title[184]; char chk[8]; uint8_t conflict, review; } prs[8];
  uint8_t nPr = 0;
};

// One chat's recent messages (fetched on demand for the detail view).
struct Detail {
  char id[64] = "";
  char title[184] = "";
  char st[16] = "";
  char env[20] = "";
  char proj[28] = "";
  char branch[36] = "";
  char model[36] = "";
  char err[64] = "";
  uint8_t more = 0;
  uint16_t tot = 0;
  uint8_t n = 0;
  uint8_t user[36];     // 1 = written by the user
  uint16_t off[36];     // message i starts at text + off[i]
  char text[6144] = "";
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
  u8cpy(t->env, o["e"] | "", sizeof t->env);
  u8cpy(t->proj, o["p"] | "", sizeof t->proj);
  u8cpy(t->branch, o["b"] | "", sizeof t->branch);
  u8cpy(t->model, o["md"] | "", sizeof t->model);
  u8cpy(t->err, o["err"] | "", sizeof t->err);
  t->more = o["more"] | 0;
  t->tot = o["tot"] | 0;
  size_t used = 0;
  for (JsonArray m : o["m"].as<JsonArray>()) {
    if (t->n >= 36) break;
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
  if (doc["ota"].is<const char *>()) {
    otaHandleControl(doc.as<JsonObject>());
    return;
  }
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
      if (d.nThr >= 16) break;
      strlcpy(d.thr[d.nThr].id, t["id"] | "", sizeof d.thr[0].id);
      u8cpy(d.thr[d.nThr].title, t["t"] | "", sizeof d.thr[0].title);
      u8cpy(d.thr[d.nThr].env, t["e"] | "", sizeof d.thr[0].env);
      u8cpy(d.thr[d.nThr].proj, t["p"] | "", sizeof d.thr[0].proj);
      u8cpy(d.thr[d.nThr].st, t["st"] | "", sizeof d.thr[0].st);
      u8cpy(d.thr[d.nThr].age, t["ag"] | "", sizeof d.thr[0].age);
      d.thr[d.nThr].run = t["r"] | 0;
      d.nThr++;
    }
    strlcpy(d.target, doc["target"] | "bot", sizeof d.target);
    const char *tn = doc["tname"] | (const char *)nullptr;
    if (tn && tn[0]) u8cpy(d.targetName, tn, sizeof d.targetName);
    else if (!strcmp(d.target, "bot") || !strncmp(d.target, "bot:", 4)) strlcpy(d.targetName, "Bot", sizeof d.targetName);
    else if (!strcmp(d.target, "latest")) strlcpy(d.targetName, "Latest", sizeof d.targetName);
    else if (!strcmp(d.target, "new")) strlcpy(d.targetName, "New chat", sizeof d.targetName);
    else strlcpy(d.targetName, "Chat", sizeof d.targetName);
  }
  if (doc["model"].is<const char *>()) {
    strlcpy(d.model, doc["model"] | "auto", sizeof d.model);
    const char *mn = doc["mname"] | (const char *)nullptr;
    if (mn && mn[0]) u8cpy(d.modelName, mn, sizeof d.modelName);
    else if (!strcmp(d.model, "thread")) strlcpy(d.modelName, "Thread", sizeof d.modelName);
    else strlcpy(d.modelName, "Auto", sizeof d.modelName);
  }
  if (doc["models"].is<JsonArray>()) {
    d.nMdl = 0;
    for (JsonObject m : doc["models"].as<JsonArray>()) {
      if (d.nMdl >= 12) break;
      strlcpy(d.models[d.nMdl].id, m["id"] | "", sizeof d.models[0].id);
      u8cpy(d.models[d.nMdl].label, m["l"] | "", sizeof d.models[0].label);
      d.models[d.nMdl].rem = m["r"].is<int>() ? (int8_t)(m["r"] | -1) : -1;
      d.nMdl++;
    }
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
    const char *committed = v["c"] | (const char *)nullptr;
    const char *fullText = v["text"] | "";
    u8cpy(d.vtext, committed ? committed : fullText, sizeof d.vtext);
    u8cpy(d.vpartial, v["p"] | "", sizeof d.vpartial);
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
struct Settings {
  uint8_t bright = 1;  // index into BRIGHTS
  uint8_t sleep = 2;   // index into SLEEP_S (screen-off time), default 15 s
  bool voiceAuto = false;  // false: recognised text waits for approval; true: sends after a countdown
  bool glassUi = false;    // false: classic Pixel pet UI (default); true: Liquid Glass minimal UI
  uint8_t pet = 0;         // which pet of the pack (Pixel theme only)
};
static Settings cfg;
static SemaphoreHandle_t cfgMtx;
static Preferences prefs;
static const uint8_t BRIGHTS[] = {60, 130, 220};
static const char *BRIGHT_NAMES[] = {"low", "mid", "high"};
static const uint16_t SLEEP_S[] = {5, 10, 15, 30, 60, 120, 300, 0};  // 0 = never
static const char *SLEEP_NAMES[] = {"5s", "10s", "15s", "30s", "1m", "2m", "5m", "never"};
static const int N_SLEEP = sizeof(SLEEP_S) / sizeof(SLEEP_S[0]);

static void loadCfg() {
  prefs.begin("tamacode", true);
  cfg.bright = prefs.getUChar("bri", 1);
  cfg.sleep = prefs.getUChar("slp2", 2);
  cfg.voiceAuto = prefs.getBool("vauto", false);
  cfg.glassUi = prefs.getBool("glass", false);
  cfg.pet = prefs.getUChar("pet", 0);
  prefs.end();
  if (cfg.bright >= 3) cfg.bright = 1;
  if (cfg.sleep >= N_SLEEP) cfg.sleep = 2;
}
static void saveCfg() {
  xSemaphoreTake(cfgMtx, portMAX_DELAY);
  prefs.begin("tamacode", false);
  prefs.putUChar("bri", cfg.bright);
  prefs.putUChar("slp2", cfg.sleep);
  prefs.putBool("vauto", cfg.voiceAuto);
  prefs.putBool("glass", cfg.glassUi);
  prefs.putUChar("pet", cfg.pet);
  prefs.end();
  xSemaphoreGive(cfgMtx);
}

// ---------------------------------------------------------------- screens
enum Screen { HOME, BARS, SETTINGS, SETUP, VOICE, THREADS, MODELS, TLIST, DETAIL, PRS, BATTERY };  // TLIST/DETAIL: chats, PRS: pull requests
static Screen threadsReturn = SETTINGS;  // where the chat picker returns to
static int thrScroll = 0, mdlScroll = 0;
static uint32_t manualSyncMs = 0;  // visual pulse after manual @@SYNC refresh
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
  bool btOnly = !ok && bleIsConnected();
  cv->fillRect(CX + 22, y + 3, 8, 8, ok ? P_GREEN : btOnly ? P_BLUE : P_RED);
  pt(ok ? (dataSrc == 1 ? "USB" : "BLE") : btOnly ? "BLE..." : "no link", CX + 38, y, 2, P_DIM, 0);
}

static void drawHome(const Data &d) {
  uint32_t now = millis();
  bool charging = chargeAnimMs && now - chargeAnimMs < CHARGE_ANIM_MS;
  if (d.n == 0 && !charging) {
    drawDial(0, false);
    pt(d.ok ? "no limits" : bleIsConnected() ? "syncing trine" : "pair in trine", CX, 60, 2, P_DIM);
    drawStatus(390);
    return;
  }
  if (charging) {  // plug-in effect: a blue sweep fills the ring, bolt + label
    float t = (now - chargeAnimMs) / (float)CHARGE_ANIM_MS;
    float f = t < 0.7f ? t / 0.7f : 1.0f;
    drawDial(f, true, P_BLUE);
    drawBolt(CX - 18, 48, 6, P_BLUE);
    pt("CHARGING", CX, 368, 2, P_BLUE);
    drawStatus(390);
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
  // Keep provider label strictly inside the circular gauge ring at y=52 (~172 px safe width -> 14 chars at 12 px).
  if (strlen(nm) > 14) { nm[13] = '.'; nm[14] = 0; }
  if (na) snprintf(pc, sizeof pc, "--");
  else snprintf(pc, sizeof pc, "%d%%", (int)(dispLeft + 0.5f));
  pt(nm, CX, 52, 2, P_DIM);
  pt(pc, CX, 72, 4, na ? P_DIM : leftColor(dispLeft));
  if (na) snprintf(bot, sizeof bot, "unavailable");
  else { remainOf(a, rem, sizeof rem); snprintf(bot, sizeof bot, "resets in %s", rem); }
  if (holdFrac >= 0) pt("HOLD: SETTINGS", CX, 368, 2, P_WHITE);
  else pt(bot, CX, 368, 2, P_DIM);
  drawStatus(390);

  // pips: which limit is shown (kept safely inside the lower gauge arc)
  int n = d.n > 8 ? 8 : d.n, gap = 12, x0 = CX - (n - 1) * gap / 2;
  for (int i = 0; i < n; i++) cv->fillRect(x0 + i * gap - 3, 412, 6, 6, i == sel ? P_WHITE : P_TRACK);
}

static const int ROWS_PER_PAGE = 5;
static int pageCount(int n) {
  int per = cfg.glassUi ? 4 : ROWS_PER_PAGE;
  return n <= 0 ? 1 : (n + per - 1) / per;
}

static void drawBars(const Data &d) {
  const int BX = 93, SEGS = 20, SW = 12, GAP = 2, BH = 14, BW = SEGS * (SW + GAP) - GAP;
  drawStatus(50);
  if (d.n == 0) { pt("no data", CX, CY - 7, 2, P_DIM); return; }
  int pages = pageCount(d.n);
  if (usagePage >= pages) usagePage = pages - 1;
  if (usagePage < 0) usagePage = 0;
  int first = usagePage * ROWS_PER_PAGE;
  for (int r = 0; r < ROWS_PER_PAGE && first + r < d.n; r++) {
    const Item &it = d.items[first + r];
    int y = 84 + r * 58;
    bool na = it.used < 0;
    float left = leftOf(it);
    char nm[40], pc[12], rem[24];
    fullName(it, nm, sizeof nm);
    if (strlen(nm) > 18) { nm[17] = '.'; nm[18] = 0; }
    if (na) snprintf(pc, sizeof pc, "--");
    else snprintf(pc, sizeof pc, "%d%%", (int)(left + 0.5f));
    pt(nm, BX, y, 2, P_WHITE, 0);
    pt(pc, BX + BW, y, 2, na ? P_DIM : leftColor(left), 2);
    segBar(BX, y + 19, SEGS, SW, GAP, BH, left, leftColor(left));
    if (na) snprintf(rem, sizeof rem, "unavailable");
    else { char t[16]; remainOf(it, t, sizeof t); snprintf(rem, sizeof rem, "resets %s", t); }
    pt(rem, BX + BW, y + 37, 2, P_DIM, 2);
  }
  if (pages > 1) {
    int gap = 14, x0 = CX - (pages - 1) * gap / 2;
    for (int i = 0; i < pages; i++) cv->fillRect(x0 + i * gap - 4, 398, 8, 8, i == usagePage ? P_WHITE : P_TRACK);
    pt("< swipe page >", CX, 414, 1, P_DIM);
  }
}

// Scrollable settings rows (touch targets share these rectangles; larger hit targets inside safe circle).
static const int SET_X = 78, SET_W = 304, SET_H = 48, SET_Y0 = 86, SET_PITCH = 56, SET_VIS = 5, SET_ROWS = 11;
static int setScroll = 0;
static int maxSetScroll() {
  int vis = cfg.glassUi ? 4 : SET_VIS;
  return SET_ROWS > vis ? SET_ROWS - vis : 0;
}
static String btStatusLine() {
  if (bleIsSubscribed()) return String("trine linked (MTU ") + String(bleMtu()) + ")";
  if (bleIsConnected()) return "trine connecting...";
  return "waiting for trine";
}
static void formatSettingRow(int idx, const Data &d, char *out, size_t cap) {
  switch (idx) {
    case 0: snprintf(out, cap, "Theme: %s", cfg.glassUi ? "Glass" : "Pixel"); break;
    case 1: {
      char tn[18];
      snprintf(tn, sizeof tn, "%s", d.targetName[0] ? d.targetName : "Bot");
      snprintf(out, cap, "Send: %s", tn);
      break;
    }
    case 2: {
      char mn[18];
      snprintf(mn, sizeof mn, "%s", d.modelName[0] ? d.modelName : "Auto");
      snprintf(out, cap, "Model: %s", mn);
      break;
    }
    case 3: snprintf(out, cap, "Voice: %s", cfg.voiceAuto ? "auto send" : "approve"); break;
    case 4: {
      bool syncing = manualSyncMs && millis() - manualSyncMs < 2000;
      snprintf(out, cap, syncing ? "Syncing now..." : "Sync now");
      break;
    }
    case 5: snprintf(out, cap, "Sleep: %s", SLEEP_NAMES[cfg.sleep]); break;
    case 6: snprintf(out, cap, "Bright: %s", BRIGHT_NAMES[cfg.bright]); break;
    case 7:
      if (cfg.glassUi) snprintf(out, cap, "Battery: %d%%", batPct);
      else snprintf(out, cap, "Pet: %s", pet.ok ? pet.name : "-");
      break;
    case 8: snprintf(out, cap, "Bluetooth setup"); break;
    case 9: snprintf(out, cap, "Reset BT link"); break;
    default: snprintf(out, cap, "Back"); break;
  }
}
static void drawSettings(const Data &d) {
  pt("SETTINGS", CX, 52, 2, P_WHITE);
  if (setScroll > maxSetScroll()) setScroll = maxSetScroll();
  for (int r = 0; r < SET_VIS; r++) {
    int i = setScroll + r;
    if (i >= SET_ROWS) break;
    int y = SET_Y0 + r * SET_PITCH;
    char row[40];
    formatSettingRow(i, d, row, sizeof row);
    if (strlen(row) > 22) { row[21] = '.'; row[22] = 0; }
    uint16_t edge = i == SET_ROWS - 1 ? P_DIM : i == 0 ? P_GREEN : (i == 1 || i == 2) ? P_ORANGE : P_BLUE;
    cv->fillRect(SET_X, y, SET_W, SET_H, P_TRACK);
    cv->fillRect(SET_X, y, 5, SET_H, edge);
    pt(row, SET_X + 18, y + SET_H / 2 - 7, 2, P_WHITE, 0);
  }
  if (SET_ROWS > SET_VIS) {
    int th = SET_VIS * SET_PITCH - 8;
    cv->fillRect(SET_X + SET_W + 6, SET_Y0, 4, th, P_TRACK);
    int bh = th * SET_VIS / SET_ROWS;
    if (bh < 14) bh = 14;
    cv->fillRect(SET_X + SET_W + 6, SET_Y0 + (th - bh) * setScroll / maxSetScroll(), 4, bh, P_DIM);
  }
  pt(bleDeviceName(), CX, 384, 2, P_DIM);
  pt(btStatusLine().c_str(), CX, 404, 1, P_DIM);
}

// ---- Bluetooth pairing screen
static void startBtSetup() {
  bleSetAdvertisingEnabled(true);
  bleSetPairingMode(true);
}
static void stopBtSetup() {
  bleSetPairingMode(false);
}

static void drawSetup() {
  pt("BLUETOOTH", CX, 54, 2, P_WHITE);
  if (bleIsSubscribed()) {
    pt("Connected!", CX, 138, 3, P_GREEN);
    pt(bleDeviceName(), CX, 192, 2, P_WHITE);
    char mtuBuf[32];
    snprintf(mtuBuf, sizeof mtuBuf, "MTU %u  RX %luB", (unsigned)bleMtu(), (unsigned long)bleRxBytes());
    pt(mtuBuf, CX, 232, 2, P_DIM);
    pt("Synced with trine", CX, 286, 2, P_DIM);
    pt("tap to return", CX, 388, 2, P_DIM);
    return;
  }
  pt("Open trine app", CX, 126, 2, P_WHITE);
  pt("Settings > Tama3code", CX, 156, 2, P_BLUE);
  pt("and tap this device:", CX, 186, 2, P_DIM);
  cv->fillRect(CX - 150, 224, 300, 48, P_TRACK);
  cv->fillRect(CX - 150, 224, 4, 48, P_BLUE);
  pt(bleDeviceName(), CX, 240, 2, P_WHITE);
  pt(bleIsConnected() ? "Handshaking..." : "Advertising BLE...", CX, 300, 2, bleIsConnected() ? P_GREEN : P_DIM);
  pt("tap screen to close", CX, 388, 2, P_DIM);
}

// ---------------------------------------------------------------- voice input
// Hold BOOT: record. Release: the audio goes to the bridge (T3 transcribes it), the text comes back,
// a 3 s countdown runs (tap = cancel), then the bridge sends it to the latest T3 thread.
enum VState { V_NONE, V_REC, V_UP, V_TEXT, V_SENDING, V_DONE, V_ERR };
static VState vs = V_NONE;
static uint32_t vsMs = 0, vId = 0, vBaseId = 0;
static char vText[1536], vPartial[512], vTo[64], vErr[64];
static uint8_t vRun = 0;  // chosen chat is working now: offer QUEUE / STEER instead of SEND
static float voiceCancelDrag = 0.0f;  // 0..1 swipe-down cancel preview intensity in Glass mode
static const uint32_t VOICE_CONFIRM_MS = 3000;
static char detId[64] = "";      // chat shown in the detail view
static char voiceTo[64] = "";    // a recording made from the detail view goes to this chat
static Screen voiceReturn = HOME;  // where the voice flow ends up afterwards

// Real-time BLE IMA ADPCM streaming state (ESP32-S3 -> GlassCode over TAMA_BLE_AUDIO_UUID).
static bool bleVoiceActive = false;
static uint16_t bleVoiceSession = 0;
static uint16_t bleVoiceSeq = 0;
static size_t bleVoiceSentSamples = 0;
static ImaAdpcmState bleAdpcm;

static const uint8_t *JP_FONT = u8g2_font_b16_t_japanese3;  // 16 px at 1x: crisp, and the most kanji
static const int JP_LINE_H = 22, V_VISIBLE = 10, V_TEXT_X = 88, V_TEXT_W = 286, V_TEXT_Y = 98;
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

static const int BTN_Y = 342, BTN_H = 38, BTN_W = 108, BTN_CANCEL_X = 114, BTN_SEND_X = 244;
// three buttons when the chat is busy: CANCEL / QUEUE (run after the current turn) / STEER (redirect it)
static const int BTN3_W = 82, BTN3_X[3] = {100, 192, 284};
static void drawButton(int x, int w, const char *label, uint16_t fill, uint16_t edge) {
  cv->fillRect(x, BTN_Y, w, BTN_H, fill);
  if (edge) cv->fillRect(x, BTN_Y, 4, BTN_H, edge);
  pt(label, x + w / 2 + (edge ? 2 : 0), BTN_Y + 11, 2, P_WHITE);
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
  jt(tl, V_TEXT_X, 66, P_DIM);
  if (vRun) jt("作業中", V_TEXT_X + V_TEXT_W - 44, 66, P_ORANGE);  // the chosen chat is working
  cv->drawFastHLine(V_TEXT_X, 88, V_TEXT_W, P_TRACK);  // header rule (tap the title to change the chat)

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
    cv->fillRect(380, V_TEXT_Y, 4, th, P_TRACK);
    int h = th * V_VISIBLE / vNLines;
    if (h < 10) h = 10;
    int y = V_TEXT_Y + (th - h) * vScroll / maxVoiceScroll();
    cv->fillRect(380, y, 4, h, P_DIM);
  }
  if (cfg.voiceAuto) {
    pt("tap to cancel", CX, 386, 2, P_DIM);
  } else {
    if (vRun) {
      jtc("QUEUE=次に実行  STEER=軌道修正", CX, 320, P_DIM);
      drawButton(BTN3_X[0], BTN3_W, "CANCEL", P_TRACK, P_RED);
      drawButton(BTN3_X[1], BTN3_W, "QUEUE", RGB565(44, 110, 72), 0);
      drawButton(BTN3_X[2], BTN3_W, "STEER", RGB565(150, 84, 52), 0);
    } else {
      drawButton(BTN_CANCEL_X, BTN_W, "CANCEL", P_TRACK, P_RED);
      drawButton(BTN_SEND_X, BTN_W, "SEND", RGB565(44, 110, 72), 0);
    }
  }
}

static uint32_t perfStaticUs = 0, perfFlushUs = 0, perfPetUs = 0, perfGlassUs = 0;
static uint16_t *shown = nullptr, *bandBuf = nullptr, *bandBuf2 = nullptr;
static bool glassFaceMode = true;  // Glass Home: true = glowing companion eyes, false = numeric usage dial
static float eyeLookX = 0.0f, eyeLookY = 0.0f, eyeTargetX = 0.0f, eyeTargetY = 0.0f;
static uint32_t eyeGazeUntilMs = 0, eyeNextGlanceMs = 0, eyeBlinkAtMs = 0, eyeBlinkEndMs = 0;
static uint32_t eyeHappyUntilMs = 0, eyeBounceStartMs = 0, eyeWinkUntilMs = 0;
static int8_t eyeWinkSide = 0;
static int eyeForceMood = -1;  // dev override via "@@FACE <mood>" (-1 = auto)

// Dual-core ping-pong renderer: Core 0 renders strip N+1 while Core 1 pushes strip N over 80MHz QSPI!
struct GlassJob {
  uint8_t kind = 0;  // 0 = glassRenderBand, 1 = glassRenderSlideBand, 2 = glassRenderCompanionBand
  int y0 = 0, h = 0, x0 = 0, w = 0;
  const uint16_t *srcA = nullptr, *srcB = nullptr;
  uint8_t axis = 0;
  int8_t sign = 1;
  int px = 0;
  uint16_t *out = nullptr;
  GlassEyeParams eye;
};
static GlassJob gwJob;
static SemaphoreHandle_t gwStartSem = nullptr;
static SemaphoreHandle_t gwDoneSem = nullptr;
static bool gwReady = false;

static void glassWorkerTask(void *) {
  for (;;) {
    xSemaphoreTake(gwStartSem, portMAX_DELAY);
    const GlassJob &j = gwJob;
    if (j.kind == 0) {
      glassRenderBand(j.y0, j.h, j.x0, j.w, j.srcA, j.out);
    } else if (j.kind == 1) {
      glassRenderSlideBand(j.y0, j.h, j.x0, j.w, j.srcA, j.srcB, j.axis, j.sign, j.px, j.out);
    } else {
      glassRenderCompanionBand(j.y0, j.h, j.eye, j.out);
    }
    xSemaphoreGive(gwDoneSem);
  }
}

static void initGlassWorker() {
  if (gwReady || !bandBuf || !bandBuf2) return;
  gwStartSem = xSemaphoreCreateBinary();
  gwDoneSem = xSemaphoreCreateBinary();
  if (gwStartSem && gwDoneSem) {
    if (xTaskCreatePinnedToCore(glassWorkerTask, "glass0", 4096, nullptr, 2, nullptr, 0) == pdPASS) {
      gwReady = true;
    }
  }
}

static void drawGlassChatList(const Data &d);
static void drawGlassPrs(const Data &d);

// ---------------------------------------------------------------- Liquid Glass UI screens
static const uint16_t G_WHITE = glassRgb565(246, 249, 255);
static const uint16_t G_DIM = glassRgb565(138, 150, 172);
static const uint16_t G_MINT = glassRgb565(56, 240, 184);
static const uint16_t G_BLUE = glassRgb565(42, 136, 255);
static const uint16_t G_AMBER = glassRgb565(255, 168, 56);
static const uint16_t G_CORAL = glassRgb565(255, 76, 62);
static const uint16_t G_PILL = glassRgb565(20, 25, 36);
static const uint16_t G_PILL_HI = glassRgb565(28, 38, 56);
static const uint16_t G_BORDER = glassRgb565(76, 94, 126);

static bool hasLiveCaptionText() {
  return vText[0] != 0 || vPartial[0] != 0;
}

static bool isAsciiOnly(const char *s) {
  if (!s) return true;
  for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
    if (*p >= 0x80) return false;
  }
  return true;
}

// Render centered live captions in Glass mode:
// - Pure ASCII uses crisp 4-bit AA Inter Bold (44px / 36px) + optical halation matching the reference.
// - UTF-8 Japanese uses 2x scaled u8g2 Japanese font centered cleanly inside the glass ring,
//   with committed text in bright white and tentative partial words in soft translucent gray.
static void drawGlassLiveCaptionsAny(const char *committed, const char *partial, int cy, uint8_t textAlpha) {
  if (isAsciiOnly(committed) && isAsciiOnly(partial)) {
    glassDrawLiveCaptions(bg, committed, partial, cy, textAlpha);
    return;
  }
  // Combine committed + partial and wrap at 1x width = 148 px (296 px at 2x scale).
  char full[1536];
  size_t cLen = committed ? strlen(committed) : 0;
  size_t pLen = partial ? strlen(partial) : 0;
  if (cLen >= sizeof(full) - 1) cLen = sizeof(full) - 1;
  memcpy(full, committed ? committed : "", cLen);
  size_t off = cLen;
  if (pLen > 0 && off + 1 < sizeof(full)) {
    size_t copyP = pLen < sizeof(full) - 1 - off ? pLen : sizeof(full) - 1 - off;
    memcpy(full + off, partial, copyP);
    off += copyP;
  }
  full[off] = 0;
  if (off == 0) return;

  int starts[32], lens[32];
  int nl = wrapText(full, 146, starts, lens, 32);
  if (nl <= 0) return;

  // Keep the latest 5 lines so live speech always stays centered inside the round glass.
  int firstLine = nl > 5 ? nl - 5 : 0;
  int shownLines = nl - firstLine;
  const int pitch = 36;
  int totalH = shownLines * pitch;
  int y0 = cy - totalH / 2 + 26;

  uint8_t cr = (uint8_t)((244 * textAlpha) >> 8);
  uint8_t cg = (uint8_t)((248 * textAlpha) >> 8);
  uint8_t cb = (uint8_t)((255 * textAlpha) >> 8);
  uint16_t colCommitted = glassRgb565(cr, cg, cb);
  uint8_t pr = (uint8_t)((132 * textAlpha) >> 8);
  uint8_t pg = (uint8_t)((146 * textAlpha) >> 8);
  uint8_t pb = (uint8_t)((172 * textAlpha) >> 8);
  uint16_t colPartial = glassRgb565(pr, pg, pb);

  cv->setFont(JP_FONT);
  cv->setTextSize(2);
  cv->setUTF8Print(true);
  for (int i = 0; i < shownLines; i++) {
    int li = firstLine + i;
    int s0 = starts[li];
    int len = lens[li];
    if (len <= 0) continue;
    char lineBuf[192];
    int n = len < 191 ? len : 191;
    memcpy(lineBuf, full + s0, n);
    lineBuf[n] = 0;

    int16_t bx1, by1;
    uint16_t bw, bh;
    cv->getTextBounds(lineBuf, 0, 0, &bx1, &by1, &bw, &bh);
    int penX = CX - (bx1 + (int)bw) / 2;
    int baseY = y0 + i * pitch;

    if ((size_t)s0 >= cLen) {
      cv->setTextColor(colPartial);
      cv->setCursor(penX, baseY);
      cv->print(lineBuf);
    } else if ((size_t)(s0 + n) <= cLen) {
      cv->setTextColor(colCommitted);
      cv->setCursor(penX, baseY);
      cv->print(lineBuf);
    } else {
      // Line spans committed -> partial boundary: draw committed prefix bright, partial suffix dim.
      int split = (int)(cLen - (size_t)s0);
      char cPart[192], pPart[192];
      memcpy(cPart, lineBuf, split);
      cPart[split] = 0;
      strlcpy(pPart, lineBuf + split, sizeof pPart);
      cv->setTextColor(colCommitted);
      cv->setCursor(penX, baseY);
      cv->print(cPart);
      cv->setTextColor(colPartial);
      cv->print(pPart);
    }
  }
  cv->setTextSize(1);
  cv->setUTF8Print(false);
}

static GlassFrameParams glassParamsFor(const Data &d, uint32_t now) {
  GlassFrameParams p;
  p.timeSec = now * 0.001f;
  p.gaugeFrac = -1.0f;
  p.waveAmp = 0.0f;
  p.voiceEnergy = 0.0f;
  p.refractStrength = 0;  // 0 = direct sharp interior (slides always apply full edge refraction)

  if (otaIsActive()) {
    OtaStatus ost = otaGetStatus();
    if (ost.phase == OTA_REBOOTING) {
      p.mood = GLASS_DONE;
      p.gaugeFrac = 1.0f;
    } else if (ost.phase == OTA_ERROR) {
      p.mood = GLASS_ERROR;
    } else {
      p.mood = GLASS_PAIRING;
      p.gaugeFrac = constrain((float)ost.percent / 100.0f, 0.0f, 1.0f);
    }
    return p;
  }

  if (holdFrac >= 0.0f) {
    p.mood = GLASS_IDLE;
    p.gaugeFrac = holdFrac;
    return p;
  }
  if (pttHeld || (screen == VOICE && vs == V_REC)) {
    float lvl = (float)micLevel() / 10000.0f;
    if (voiceCancelDrag > 0.25f) {
      p.mood = GLASS_CANCEL;
      p.voiceEnergy = 0.9f;
      return p;
    }
    if (hasLiveCaptionText()) {
      // Reference 00:05.2: once live words arrive, switch from central waveform to braiding caustic ring!
      p.mood = GLASS_CAPTIONS;
      p.waveAmp = 0.0f;
      p.voiceEnergy = constrain(0.45f + lvl * 0.55f, 0.45f, 1.0f);
    } else {
      // Reference 00:01-00:02: central liquid-glass plasma wave while waiting for first words.
      p.mood = GLASS_ACTIVE;
      p.waveAmp = constrain(0.45f + lvl * 0.55f, 0.45f, 1.0f);
      p.voiceEnergy = constrain(lvl, 0.0f, 1.0f);
    }
    return p;
  }
  if (screen == SETUP) {
    p.mood = bleIsSubscribed() ? GLASS_DONE : GLASS_PAIRING;
    p.voiceEnergy = 0.25f;
    return p;
  }
  if (screen == VOICE) {
    if (voiceCancelDrag > 0.25f && (vs == V_TEXT || vs == V_UP)) {
      p.mood = GLASS_CANCEL;
      p.voiceEnergy = 0.9f;
    } else if (vs == V_UP) {
      if (hasLiveCaptionText()) {
        p.mood = GLASS_CAPTIONS;
        p.voiceEnergy = 0.72f;
      } else {
        p.mood = GLASS_ACTIVE;
        p.waveAmp = 0.58f;
        p.voiceEnergy = 0.45f;
      }
    } else if (vs == V_SENDING) {
      p.mood = GLASS_CAPTIONS;
      p.voiceEnergy = 0.55f;
    } else if (vs == V_DONE) {
      p.mood = GLASS_DONE;
      p.voiceEnergy = 0.35f;
    } else if (vs == V_ERR) {
      p.mood = GLASS_ERROR;
    } else {
      // Reference q_send: calm inset crystal crescent once final transcript is ready to send.
      p.mood = GLASS_IDLE;
      if (vs == V_TEXT && cfg.voiceAuto) {
        float left = 1.0f - (float)(now - vsMs) / VOICE_CONFIRM_MS;
        p.gaugeFrac = left < 0.0f ? 0.0f : left;
      }
    }
    return p;
  }
  if (screen == BATTERY || (chargeAnimMs && now - chargeAnimMs < CHARGE_ANIM_MS)) {
    p.mood = batCharging ? GLASS_ACTIVE : (vbusIn && batPct >= 95 ? GLASS_DONE : GLASS_IDLE);
    return p;
  }
  if (screen == HOME) {
    if (glassFaceMode && eyeHappyUntilMs && now < eyeHappyUntilMs) p.mood = GLASS_DONE;
    else if (!strcmp(d.activity, "waiting")) p.mood = GLASS_WAITING;
    else if (!strcmp(d.activity, "running")) { p.mood = GLASS_ACTIVE; p.voiceEnergy = 0.35f; }
    else if (!strcmp(d.activity, "failed")) p.mood = GLASS_ERROR;
    else if (!strcmp(d.activity, "done")) p.mood = GLASS_DONE;
    else p.mood = GLASS_IDLE;

    if (d.n > 0) {
      const Item &a = d.items[sel % d.n];
      if (a.used >= 0) p.gaugeFrac = constrain(dispLeft / 100.0f, 0.0f, 1.0f);
    }
    return p;
  }
  p.mood = GLASS_IDLE;
  return p;
}

static void drawGlassBattery() {
  bool full = vbusIn && !batCharging && batPct >= 95;
  uint16_t fillC = batCharging ? G_BLUE : full ? G_MINT : batPct > 20 ? G_WHITE : G_CORAL;
  if (batPresent) {
    // Reference 00:18.2: compact white battery icon + bold 52px percentage.
    glassDrawIconBattery(bg, CX, 188, 1.12f, batPct, batCharging, glassRgb565(225, 232, 245), fillC);
    char pc[12];
    if (full) snprintf(pc, sizeof pc, "100%%");
    else snprintf(pc, sizeof pc, "%d%%", batPct);
    glassDrawTextCentered(bg, GLASS_FONT_STAT, pc, CX, 248, G_WHITE);
    if (batCharging || full) {
      glassDrawText(bg, GLASS_FONT_SMALL, batCharging ? "Charging" : "Fully charged",
                    CX, 304, batCharging ? G_BLUE : G_MINT, 1);
    }
  } else {
    glassDrawTextCentered(bg, GLASS_FONT_TITLE, vbusIn ? "USB Power" : "No Battery", CX, CY, G_WHITE);
  }
}

static GlassEyeParams glassEyeParamsFor(const Data &d, uint32_t now, bool sleepy = false) {
  GlassEyeParams ep;
  if (eyeForceMood >= 0 && eyeForceMood <= 5) {
    ep.mood = (GlassEyeMood)eyeForceMood;
  } else if (eyeHappyUntilMs && now < eyeHappyUntilMs) {
    ep.mood = EYE_HAPPY;
  } else if (sleepy) {
    ep.mood = EYE_SLEEPY;
  } else if (!strcmp(d.activity, "done")) {
    ep.mood = EYE_HAPPY;
  } else if (!strcmp(d.activity, "waiting")) {
    ep.mood = EYE_WAITING;
  } else if (!strcmp(d.activity, "running")) {
    ep.mood = EYE_FOCUSED;
  } else if (!strcmp(d.activity, "failed")) {
    ep.mood = EYE_ERROR;
  } else {
    ep.mood = EYE_IDLE;
  }

  // Smooth gaze target updates (live finger tracking, focused scan while running, calm idle glances)
  if (now >= eyeGazeUntilMs) {
    if (ep.mood == EYE_FOCUSED) {
      eyeTargetX = 0.65f * sinf(now * 0.0024f);
      eyeTargetY = 0.08f * cosf(now * 0.0018f);
    } else if (ep.mood == EYE_WAITING) {
      eyeTargetX = 0.0f;
      eyeTargetY = -0.35f;
    } else if (now >= eyeNextGlanceMs) {
      int r = (int)(esp_random() % 5);
      eyeTargetX = r == 0 ? -0.68f : r == 1 ? 0.68f : 0.0f;
      eyeTargetY = r == 2 ? -0.25f : 0.0f;
      eyeNextGlanceMs = now + 2200 + (esp_random() % 3200);
    }
  }
  // Snappy spring follow when actively looking at user's finger, gentle drift when idle
  float ease = (now < eyeGazeUntilMs) ? 0.48f : 0.22f;
  eyeLookX += (eyeTargetX - eyeLookX) * ease;
  eyeLookY += (eyeTargetY - eyeLookY) * ease;

  // Natural smooth blink (~180 ms) every 3.2-6.5 s
  if (eyeBlinkAtMs == 0) eyeBlinkAtMs = now + 2800 + (esp_random() % 3200);
  float blink = 0.0f;
  if (now >= eyeBlinkAtMs) {
    eyeBlinkEndMs = now + 180;
    eyeBlinkAtMs = now + 3200 + (esp_random() % 3500);
  }
  if (now < eyeBlinkEndMs) {
    float p = (float)(eyeBlinkEndMs - now) / 180.0f;
    blink = sinf(p * PI);
  }

  // Playful spring bounce when poked / petted!
  float bounceY = 0.0f;
  if (eyeBounceStartMs && now - eyeBounceStartMs < 550) {
    float bt = (float)(now - eyeBounceStartMs) * 0.001f;
    bounceY = -14.0f * sinf(bt * 16.0f) * expf(-bt * 6.5f);
  } else {
    eyeBounceStartMs = 0;
  }

  ep.lookX = eyeLookX;
  ep.lookY = eyeLookY;
  ep.blink = ep.mood == EYE_HAPPY ? 0.0f : blink;
  ep.bobY = 2.8f * sinf(now * (2.0f * PI / 2800.0f)) + bounceY;
  ep.winkSide = (eyeWinkUntilMs && now < eyeWinkUntilMs && ep.mood != EYE_HAPPY) ? eyeWinkSide : 0;
  return ep;
}

static void glassLookAt(int x, int y) {
  eyeTargetX = constrain((float)(x - CX) / 120.0f, -1.0f, 1.0f);
  eyeTargetY = constrain((float)(y - 212) / 110.0f, -0.8f, 0.8f);
  eyeGazeUntilMs = millis() + 1800;
}

static void triggerEyeHappy(uint32_t durMs = 1500) {
  uint32_t now = millis();
  eyeHappyUntilMs = now + durMs;
  eyeBounceStartMs = now;
}

static void triggerEyeWink(int8_t side) {
  uint32_t now = millis();
  eyeWinkSide = side;
  eyeWinkUntilMs = now + 380;
  eyeBounceStartMs = now;
}

// Ultra-fast eye-only partial push (~6-8 ms = 120+ FPS capable!) for zero-lag live finger tracking!
static void pushGlassEyesOnly(const GlassEyeParams &ep) {
  if (!gwReady) {
    for (int ey = EYE_BOX_Y; ey < EYE_BOX_Y + EYE_BOX_H; ey += 16) {
      int eh = (ey + 16 <= EYE_BOX_Y + EYE_BOX_H) ? 16 : (EYE_BOX_Y + EYE_BOX_H - ey);
      glassRenderCompanionBand(ey, eh, ep, bandBuf);
      gfx->draw16bitBeRGBBitmap(EYE_BOX_X, ey, bandBuf, EYE_BOX_W, eh);
    }
    return;
  }
  struct Strip { int y0, h; };
  Strip strips[10];
  int n = 0;
  for (int ey = EYE_BOX_Y; ey < EYE_BOX_Y + EYE_BOX_H && n < 10; ey += 16) {
    int eh = (ey + 16 <= EYE_BOX_Y + EYE_BOX_H) ? 16 : (EYE_BOX_Y + EYE_BOX_H - ey);
    strips[n++] = {ey, eh};
  }
  uint16_t *bufs[2] = {bandBuf, bandBuf2};
  gwJob = {2, strips[0].y0, strips[0].h, EYE_BOX_X, EYE_BOX_W, nullptr, nullptr, 0, 1, 0, bufs[0], ep};
  xSemaphoreGive(gwStartSem);
  for (int i = 0; i < n; i++) {
    xSemaphoreTake(gwDoneSem, portMAX_DELAY);
    uint16_t *readyBuf = bufs[i & 1];
    if (i + 1 < n) {
      gwJob = {2, strips[i + 1].y0, strips[i + 1].h, EYE_BOX_X, EYE_BOX_W, nullptr, nullptr, 0, 1, 0, bufs[(i + 1) & 1], ep};
      xSemaphoreGive(gwStartSem);
    }
    gfx->draw16bitBeRGBBitmap(EYE_BOX_X, strips[i].y0, readyBuf, EYE_BOX_W, strips[i].h);
  }
}

static void drawGlassHome(const Data &d) {
  uint32_t now = millis();
  if (pttHeld) {
    if (hasLiveCaptionText()) {
      uint8_t ta = voiceCancelDrag > 0.25f ? 92 : 255;
      drawGlassLiveCaptionsAny(vText, vPartial, voiceCancelDrag > 0.25f ? CY - 14 : CY, ta);
      if (voiceCancelDrag > 0.25f) glassDrawIconCancelX(bg, CX, 328, 36.0f, G_CORAL);
    }
    return;
  }
  if (chargeAnimMs && now - chargeAnimMs < CHARGE_ANIM_MS) {
    drawGlassBattery();
    return;
  }

  // @ahm3dhub-inspired Liquid Glass Glowing Companion Face mode (tap center/pill to flip to numeric dial!)
  if (glassFaceMode) {
    char topLbl[32] = "TRINE";
    char pillTxt[28] = "";
    bool ok = linkFresh();
    bool btOnly = !ok && bleIsConnected();
    uint16_t dotC = ok ? G_MINT : btOnly ? G_BLUE : G_AMBER;

    if (d.n > 0) {
      sel %= d.n;
      const Item &a = d.items[sel];
      if (!strcmp(d.activity, "done")) snprintf(topLbl, sizeof topLbl, "DONE");
      else if (!strcmp(d.activity, "waiting")) snprintf(topLbl, sizeof topLbl, "WAITING");
      else if (!strcmp(d.activity, "running")) snprintf(topLbl, sizeof topLbl, "WORKING");
      else if (!strcmp(d.activity, "failed")) snprintf(topLbl, sizeof topLbl, "FAILED");
      else snprintf(topLbl, sizeof topLbl, "%s", a.name);
      if (a.used < 0) snprintf(pillTxt, sizeof pillTxt, "--");
      else snprintf(pillTxt, sizeof pillTxt, "%d%%", (int)(dispLeft + 0.5f));
    } else {
      if (bleIsConnected()) {
        snprintf(topLbl, sizeof topLbl, d.ok ? "READY" : "SYNCING");
        if (batPresent) snprintf(pillTxt, sizeof pillTxt, "BLE · %d%%", batPct);
        else snprintf(pillTxt, sizeof pillTxt, "BLE");
      } else {
        snprintf(topLbl, sizeof topLbl, "%s", bleDeviceName());
        if (batPresent) snprintf(pillTxt, sizeof pillTxt, "BAT %d%%", batPct);
        else snprintf(pillTxt, sizeof pillTxt, "PAIR");
      }
    }

    uint16_t topCol = !strcmp(d.activity, "waiting") ? G_AMBER : !strcmp(d.activity, "done") ? G_MINT : glassRgb565(98, 112, 138);
    glassDrawText(bg, GLASS_FONT_SMALL, holdFrac >= 0 ? "HOLD FOR SETTINGS" : topLbl, CX, 118, holdFrac >= 0 ? G_WHITE : topCol, 1);
    glassDrawCompanionEyes(bg, glassEyeParamsFor(d, now));

    int pw = glassMeasureText(GLASS_FONT_SMALL, pillTxt) + 40;
    if (pw < 92) pw = 92;
    glassDrawPill(bg, CX - pw / 2, 304, pw, 30, 15, glassRgb565(18, 22, 32), glassRgb565(56, 68, 92), 140);
    int tw = glassMeasureText(GLASS_FONT_SMALL, pillTxt);
    glassDrawDot(bg, (float)(CX - tw / 2 - 8), 319.0f, 3.0f, dotC);
    glassDrawTextCentered(bg, GLASS_FONT_SMALL, pillTxt, CX + 5, 319, G_WHITE);
    return;
  }

  if (d.n == 0) {
    if (bleIsConnected()) {
      glassDrawIconMic(bg, CX, 178, 1.25f, G_WHITE);
      glassDrawTextCentered(bg, GLASS_FONT_TITLE, d.ok ? "Hold to talk" : "Syncing", CX, 248, G_WHITE);
      glassDrawText(bg, GLASS_FONT_SMALL, "trine connected", CX, 294, G_BLUE, 1);
    } else {
      glassDrawIconBluetooth(bg, CX, 154, 52.0f, G_BLUE);
      glassDrawTextCentered(bg, GLASS_FONT_TITLE, "Ready to", CX, 224, G_WHITE);
      glassDrawTextCentered(bg, GLASS_FONT_TITLE, "pair", CX, 272, G_WHITE);
      glassDrawText(bg, GLASS_FONT_SMALL, bleDeviceName(), CX, 324, G_DIM, 1);
    }
    char meta[24];
    if (batPresent) snprintf(meta, sizeof meta, "%s %d%%", batCharging ? "CHG" : "BAT", batPct);
    else snprintf(meta, sizeof meta, "USB");
    glassDrawText(bg, GLASS_FONT_SMALL, meta, CX, 358, G_DIM, 1);
    return;
  }

  sel %= d.n;
  const Item &a = d.items[sel];
  bool na = a.used < 0;
  char nm[40], pc[12], rem[24], bot[36];
  if (a.label[0]) snprintf(nm, sizeof nm, "%s · %s", a.name, a.label);
  else snprintf(nm, sizeof nm, "%s", a.name);
  if (na) snprintf(pc, sizeof pc, "--");
  else snprintf(pc, sizeof pc, "%d%%", (int)(dispLeft + 0.5f));
  if (na) snprintf(bot, sizeof bot, "Unavailable");
  else { remainOf(a, rem, sizeof rem); snprintf(bot, sizeof bot, "Resets in %s", rem); }

  glassDrawText(bg, GLASS_FONT_BODY, nm, CX, 162, G_DIM, 1);
  uint16_t pctCol = na ? G_DIM : dispLeft > 25 ? G_WHITE : dispLeft > 10 ? G_AMBER : G_CORAL;
  glassDrawTextCentered(bg, GLASS_FONT_HERO, pc, CX, CY - 4, pctCol);
  glassDrawText(bg, GLASS_FONT_SMALL, holdFrac >= 0 ? "Hold for settings" : bot, CX, 294,
                holdFrac >= 0 ? G_WHITE : G_DIM, 1);

  bool ok = linkFresh();
  bool btOnly = !ok && bleIsConnected();
  uint16_t dotC = ok ? G_MINT : btOnly ? G_BLUE : G_CORAL;
  char meta[32];
  const char *linkStr = ok ? (dataSrc == 1 ? "USB" : "BLE") : btOnly ? "BLE" : "Offline";
  if (batPresent) snprintf(meta, sizeof meta, "%s · %d%%", linkStr, batPct);
  else snprintf(meta, sizeof meta, "%s · USB", linkStr);
  int mw = glassMeasureText(GLASS_FONT_SMALL, meta);
  glassDrawDot(bg, (float)(CX - mw / 2 - 10), 332.0f, 3.6f, dotC);
  glassDrawText(bg, GLASS_FONT_SMALL, meta, CX + 6, 337, G_DIM, 1);

  int n = d.n > 8 ? 8 : d.n, gap = 12, x0 = CX - (n - 1) * gap / 2;
  for (int i = 0; i < n; i++) {
    glassDrawDot(bg, (float)(x0 + i * gap), 368.0f, i == sel ? 3.0f : 2.2f,
                 i == sel ? G_WHITE : glassRgb565(64, 72, 88));
  }
}

static void drawGlassSetup() {
  if (bleIsSubscribed()) {
    glassDrawIconCheck(bg, CX, 174, 50.0f, G_MINT);
    glassDrawTextCentered(bg, GLASS_FONT_TITLE, "Connected", CX, 244, G_WHITE);
    char sub[36];
    snprintf(sub, sizeof sub, "%s · MTU %u", bleDeviceName(), (unsigned)bleMtu());
    glassDrawText(bg, GLASS_FONT_SMALL, sub, CX, 296, G_DIM, 1);
    glassDrawText(bg, GLASS_FONT_SMALL, "Tap to return", CX, 344, G_DIM, 1);
    return;
  }
  // Reference 00:13.5: vivid sapphire Bluetooth icon + bold "Ready to / pair".
  glassDrawIconBluetooth(bg, CX, 152, 54.0f, G_BLUE);
  glassDrawTextCentered(bg, GLASS_FONT_TITLE, "Ready to", CX, 224, G_WHITE);
  glassDrawTextCentered(bg, GLASS_FONT_TITLE, "pair", CX, 272, G_WHITE);
  glassDrawText(bg, GLASS_FONT_SMALL, bleDeviceName(), CX, 326, G_DIM, 1);
  if (bleIsConnected()) {
    glassDrawText(bg, GLASS_FONT_SMALL, "Handshaking...", CX, 352, G_BLUE, 1);
  }
}

static void drawGlassBars(const Data &d) {
  glassDrawText(bg, GLASS_FONT_SMALL, "USAGE LIMITS", CX, 102, G_DIM, 1);
  if (d.n == 0) {
    glassDrawTextCentered(bg, GLASS_FONT_TITLE, "No data", CX, CY, G_DIM);
    return;
  }
  // Strictly inscribed inside SLIDE_PORTAL_R (r <= 160) so text/bars NEVER touch the outer ring!
  const int BX = 123, BW = 220;
  int pages = pageCount(d.n);
  if (usagePage >= pages) usagePage = pages - 1;
  if (usagePage < 0) usagePage = 0;
  int first = usagePage * 4;
  for (int r = 0; r < 4 && first + r < d.n; r++) {
    const Item &it = d.items[first + r];
    int y = 120 + r * 52;
    bool na = it.used < 0;
    float left = leftOf(it);
    char nm[40], pc[12], rem[24];
    if (it.label[0]) snprintf(nm, sizeof nm, "%s · %s", it.name, it.label);
    else snprintf(nm, sizeof nm, "%s", it.name);
    if (na) snprintf(pc, sizeof pc, "--");
    else snprintf(pc, sizeof pc, "%d%%", (int)(left + 0.5f));

    uint16_t fcL = na ? G_DIM : left > 40 ? G_BLUE : left > 18 ? G_AMBER : G_CORAL;
    uint16_t fcR = na ? G_DIM : left > 40 ? G_MINT : left > 18 ? glassRgb565(255, 220, 120) : G_AMBER;
    glassDrawText(bg, GLASS_FONT_SMALL, nm, BX, y + 15, G_WHITE, 0);
    glassDrawText(bg, GLASS_FONT_SMALL, pc, BX + BW, y + 15, na ? G_DIM : fcR, 2);
    glassDrawProgressPill(bg, BX, y + 22, BW, 9, na ? 0.0f : left / 100.0f, G_PILL, fcL, fcR);
    if (!na) {
      remainOf(it, rem, sizeof rem);
      char rs[32];
      snprintf(rs, sizeof rs, "Resets %s", rem);
      glassDrawText(bg, GLASS_FONT_SMALL, rs, BX + BW, y + 45, G_DIM, 2);
    }
  }
  if (pages > 1) {
    int gap = 12, x0 = CX - (pages - 1) * gap / 2;
    for (int i = 0; i < pages; i++) {
      glassDrawDot(bg, (float)(x0 + i * gap), 348.0f, 3.2f,
                   i == usagePage ? G_WHITE : glassRgb565(64, 72, 88));
    }
  }
}

static const int GSET_X = 114, GSET_W = 238, GSET_H = 40, GSET_Y0 = 122, GSET_PITCH = 46, GSET_VIS = 4;

static void drawGlassSettings(const Data &d) {
  glassDrawText(bg, GLASS_FONT_SMALL, "SETTINGS", CX, 102, G_DIM, 1);
  if (setScroll > maxSetScroll()) setScroll = maxSetScroll();
  for (int r = 0; r < GSET_VIS; r++) {
    int i = setScroll + r;
    if (i >= SET_ROWS) break;
    int y = GSET_Y0 + r * GSET_PITCH;
    char row[40];
    formatSettingRow(i, d, row, sizeof row);
    bool highlight = (i == 0 || i == 1);
    glassDrawPill(bg, GSET_X, y, GSET_W, GSET_H, 13, highlight ? G_PILL_HI : G_PILL,
                  i == SET_ROWS - 1 ? glassRgb565(56, 62, 76) : G_BORDER, 145);
    glassDrawTextCentered(bg, GLASS_FONT_SMALL, row, GSET_X + GSET_W / 2, y + GSET_H / 2, G_WHITE);
  }
  if (SET_ROWS > GSET_VIS) {
    int th = GSET_VIS * GSET_PITCH - 8;
    int bh = th * GSET_VIS / SET_ROWS;
    if (bh < 16) bh = 16;
    cv->fillRect(GSET_X + GSET_W + 6, GSET_Y0, 3, th, G_PILL);
    cv->fillRect(GSET_X + GSET_W + 6, GSET_Y0 + (th - bh) * setScroll / maxSetScroll(), 3, bh, G_DIM);
  }
  glassDrawText(bg, GLASS_FONT_SMALL, bleDeviceName(), CX, 344, G_DIM, 1);
}

static void drawGlassVoice() {
  if (vs == V_REC) {
    if (hasLiveCaptionText()) {
      uint8_t ta = voiceCancelDrag > 0.25f ? 92 : 255;
      drawGlassLiveCaptionsAny(vText, vPartial, voiceCancelDrag > 0.25f ? CY - 14 : CY, ta);
      if (voiceCancelDrag > 0.25f) glassDrawIconCancelX(bg, CX, 328, 36.0f, G_CORAL);
    }
    return;
  }
  if (vs == V_UP) {
    if (hasLiveCaptionText()) {
      uint8_t ta = voiceCancelDrag > 0.25f ? 92 : 255;
      drawGlassLiveCaptionsAny(vText, vPartial, voiceCancelDrag > 0.25f ? CY - 14 : CY, ta);
      if (voiceCancelDrag > 0.25f) glassDrawIconCancelX(bg, CX, 328, 36.0f, G_CORAL);
    }
    return;
  }
  if (vs == V_SENDING) {
    if (hasLiveCaptionText()) drawGlassLiveCaptionsAny(vText, nullptr, CY - 12, 165);
    glassDrawText(bg, GLASS_FONT_SMALL, "Sending...", CX, 342, G_DIM, 1);
    return;
  }
  if (vs == V_DONE) {
    // Reference 00:09.1: hollow neon-outline emerald checkmark.
    glassDrawIconCheck(bg, CX, CY, 50.0f, G_MINT);
    return;
  }
  if (vs == V_ERR) {
    glassDrawTextCentered(bg, GLASS_FONT_TITLE, "Voice Error", CX, CY - 24, G_CORAL);
    glassDrawText(bg, GLASS_FONT_SMALL, vErr, CX, CY + 24, G_DIM, 1);
    return;
  }
  if (vs != V_TEXT) return;

  // Reference q_cancel / q_send: full-center bold captions + glowing cancel X on drag or send arrow below.
  if (voiceCancelDrag > 0.25f) {
    drawGlassLiveCaptionsAny(vText, nullptr, CY - 14, 92);
    glassDrawIconCancelX(bg, CX, 326, 36.0f, G_CORAL);
    return;
  }
  drawGlassLiveCaptionsAny(vText, nullptr, CY - 18, 255);
  if (cfg.voiceAuto) {
    glassDrawText(bg, GLASS_FONT_SMALL, "Tap to cancel", CX, 348, G_DIM, 1);
  } else if (vRun) {
    glassDrawPill(bg, BTN3_X[0], BTN_Y, BTN3_W, BTN_H, 12, G_PILL, G_CORAL, 180);
    glassDrawTextCentered(bg, GLASS_FONT_SMALL, "Cancel", BTN3_X[0] + BTN3_W / 2, BTN_Y + BTN_H / 2, G_WHITE);
    glassDrawPill(bg, BTN3_X[1], BTN_Y, BTN3_W, BTN_H, 12, glassRgb565(20, 68, 54), G_MINT, 180);
    glassDrawTextCentered(bg, GLASS_FONT_SMALL, "Queue", BTN3_X[1] + BTN3_W / 2, BTN_Y + BTN_H / 2, G_WHITE);
    glassDrawPill(bg, BTN3_X[2], BTN_Y, BTN3_W, BTN_H, 12, glassRgb565(78, 52, 24), G_AMBER, 180);
    glassDrawTextCentered(bg, GLASS_FONT_SMALL, "Steer", BTN3_X[2] + BTN3_W / 2, BTN_Y + BTN_H / 2, G_WHITE);
  } else {
    glassDrawIconSendArrow(bg, CX, 342, 34.0f, G_WHITE);
  }
}

static void pushGlassFull(const uint16_t *srcLe, const GlassFrameParams &p) {
  uint32_t t0 = micros();
  glassBeginFrame(p);
  if (!gwReady) {
    for (int y = 0; y < H; y += 8) {
      int y1 = y + 8 < H ? y + 8 : H;
      int yc = CY < y ? y : CY >= y1 ? y1 - 1 : CY;
      int x0 = rowX0[yc], w = rowX1[yc] - x0;
      if (w <= 0) continue;
      glassRenderBand(y, y1 - y, x0, w, srcLe, bandBuf);
      gfx->draw16bitBeRGBBitmap(x0, y, bandBuf, w, y1 - y);
    }
    perfGlassUs = micros() - t0;
    return;
  }
  struct Strip { int x0, y0, w, h; };
  Strip strips[64];
  int n = 0;
  for (int y = 0; y < H; y += 8) {
    int y1 = y + 8 < H ? y + 8 : H;
    int yc = CY < y ? y : CY >= y1 ? y1 - 1 : CY;
    int x0 = rowX0[yc], w = rowX1[yc] - x0;
    if (w > 0 && n < 64) strips[n++] = {x0, y, w, y1 - y};
  }
  if (n > 0) {
    uint16_t *bufs[2] = {bandBuf, bandBuf2};
    gwJob = {0, strips[0].y0, strips[0].h, strips[0].x0, strips[0].w, srcLe, nullptr, 0, 1, 0, bufs[0], {}};
    xSemaphoreGive(gwStartSem);
    for (int i = 0; i < n; i++) {
      xSemaphoreTake(gwDoneSem, portMAX_DELAY);
      uint16_t *readyBuf = bufs[i & 1];
      if (i + 1 < n) {
        gwJob = {0, strips[i + 1].y0, strips[i + 1].h, strips[i + 1].x0, strips[i + 1].w, srcLe, nullptr, 0, 1, 0, bufs[(i + 1) & 1], {}};
        xSemaphoreGive(gwStartSem);
      }
      gfx->draw16bitBeRGBBitmap(strips[i].x0, strips[i].y0, readyBuf, strips[i].w, strips[i].h);
    }
  }
  perfGlassUs = micros() - t0;
}

// Fast dual-core ping-pong partial DMA update: Core 0 renders strip N+1 while Core 1 pushes strip N
// over 80MHz QSPI (~45-55 FPS on ESP32-S3!), optionally updating the central Companion Eyes too!
static void pushGlassRimAndEyes(const uint16_t *srcLe, const GlassFrameParams &p,
                                bool updateEyes, const GlassEyeParams &ep) {
  uint32_t t0 = micros();
  glassBeginFrame(p);
  const int maxBandPixels = W * 8;
  struct Strip { uint8_t kind; int x0, y0, w, h; };
  Strip strips[96];
  int n = 0;

  int y = 0;
  while (y < H && n < 80) {
    int gx0_0, fx0_0, fx1_0, gx1_0;
    glassRowSpans(y, gx0_0, fx0_0, fx1_0, gx1_0);
    int step = (fx0_0 < fx1_0 - 32 && (fx0_0 - gx0_0) <= 132 && (gx1_0 - fx1_0) <= 132) ? 24 : 8;
    int y1 = y + step < H ? y + step : H;
    int h = y1 - y;
    int minGx0 = W, maxGx1 = 0, maxFx0 = 0, minFx1 = W;
    bool hasFlat = true;
    for (int r = y; r < y1; r++) {
      int gx0, fx0, fx1, gx1;
      glassRowSpans(r, gx0, fx0, fx1, gx1);
      if (gx0 < minGx0) minGx0 = gx0;
      if (gx1 > maxGx1) maxGx1 = gx1;
      if (fx0 >= fx1) {
        hasFlat = false;
      } else {
        if (fx0 > maxFx0) maxFx0 = fx0;
        if (fx1 < minFx1) minFx1 = fx1;
      }
    }
    if (minGx0 >= maxGx1) { y = y1; continue; }
    if (!hasFlat || maxFx0 >= minFx1 - 4 || ((maxFx0 - minGx0 + 4) * h > maxBandPixels) ||
        ((maxGx1 - minFx1 + 4) * h > maxBandPixels)) {
      if (h > 8) { y1 = y + 8; h = 8; }
      minGx0 = W; maxGx1 = 0;
      for (int r = y; r < y1; r++) {
        int gx0, fx0, fx1, gx1;
        glassRowSpans(r, gx0, fx0, fx1, gx1);
        if (gx0 < minGx0) minGx0 = gx0;
        if (gx1 > maxGx1) maxGx1 = gx1;
      }
      int x0 = minGx0 & ~1;
      int x1 = (maxGx1 + 1) & ~1;
      if (x1 > W) x1 = W;
      int w = x1 - x0;
      if (w > 0) strips[n++] = {0, x0, y, w, h};
    } else {
      int lx0 = minGx0 & ~1;
      int lx1 = (maxFx0 + 1) & ~1;
      int lw = lx1 - lx0;
      if (lw > 0 && n < 80) strips[n++] = {0, lx0, y, lw, h};
      int rx0 = minFx1 & ~1;
      int rx1 = (maxGx1 + 1) & ~1;
      if (rx1 > W) rx1 = W;
      int rw = rx1 - rx0;
      if (rw > 0 && n < 80) strips[n++] = {0, rx0, y, rw, h};
    }
    y = y1;
  }

  if (updateEyes) {
    // Queue compact 16-row eye strips (202 x 16 = 3232 px < 3728 maxBandPixels -> 9 strips!)
    for (int ey = EYE_BOX_Y; ey < EYE_BOX_Y + EYE_BOX_H && n < 96; ey += 16) {
      int eh = (ey + 16 <= EYE_BOX_Y + EYE_BOX_H) ? 16 : (EYE_BOX_Y + EYE_BOX_H - ey);
      strips[n++] = {2, EYE_BOX_X, ey, EYE_BOX_W, eh};
    }
  }

  if (n > 0) {
    if (!gwReady) {
      for (int i = 0; i < n; i++) {
        if (strips[i].kind == 2) glassRenderCompanionBand(strips[i].y0, strips[i].h, ep, bandBuf);
        else glassRenderBand(strips[i].y0, strips[i].h, strips[i].x0, strips[i].w, srcLe, bandBuf);
        gfx->draw16bitBeRGBBitmap(strips[i].x0, strips[i].y0, bandBuf, strips[i].w, strips[i].h);
      }
    } else {
      uint16_t *bufs[2] = {bandBuf, bandBuf2};
      gwJob = {strips[0].kind, strips[0].y0, strips[0].h, strips[0].x0, strips[0].w, srcLe, nullptr, 0, 1, 0, bufs[0], ep};
      xSemaphoreGive(gwStartSem);
      for (int i = 0; i < n; i++) {
        xSemaphoreTake(gwDoneSem, portMAX_DELAY);
        uint16_t *readyBuf = bufs[i & 1];
        if (i + 1 < n) {
          const Strip &nx = strips[i + 1];
          gwJob = {nx.kind, nx.y0, nx.h, nx.x0, nx.w, srcLe, nullptr, 0, 1, 0, bufs[(i + 1) & 1], ep};
          xSemaphoreGive(gwStartSem);
        }
        gfx->draw16bitBeRGBBitmap(strips[i].x0, strips[i].y0, readyBuf, strips[i].w, strips[i].h);
      }
    }
  }
  perfGlassUs = micros() - t0;
}

// What the panel currently shows of the static layer. Most frames change only the ring, a number or
// a spinner, so only rows bands that differ are sent (a full 466x466 push takes ~56 ms).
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
static void drawGlassOta() {
  OtaStatus ost = otaGetStatus();
  if (ost.phase == OTA_REBOOTING) {
    glassDrawIconCheck(bg, CX, 176, 52.0f, G_MINT);
    glassDrawTextCentered(bg, GLASS_FONT_TITLE, "Updated", CX, 248, G_WHITE);
    glassDrawText(bg, GLASS_FONT_SMALL, "Rebooting...", CX, 298, G_MINT, 1);
    return;
  }
  if (ost.phase == OTA_ERROR) {
    glassDrawIconCancelX(bg, CX, 176, 42.0f, G_CORAL);
    glassDrawTextCentered(bg, GLASS_FONT_TITLE, "Update failed", CX, 248, G_CORAL);
    glassDrawText(bg, GLASS_FONT_SMALL, ost.errorMsg[0] ? ost.errorMsg : "Retry from trine", CX, 298, G_DIM, 1);
    return;
  }

  glassDrawText(bg, GLASS_FONT_SMALL,
                ost.phase == OTA_VERIFYING ? "VERIFYING" : "UPDATING", CX, 136, G_BLUE, 1);
  char pc[12];
  snprintf(pc, sizeof pc, "%u%%", (unsigned)ost.percent);
  glassDrawTextCentered(bg, GLASS_FONT_HERO, pc, CX, CY - 10, G_WHITE);
  glassDrawProgressPill(bg, 128, 286, 210, 10,
                        constrain((float)ost.percent / 100.0f, 0.0f, 1.0f), G_PILL, G_BLUE, G_MINT);
  char sub[48];
  snprintf(sub, sizeof sub, "v%s · %lu/%lu KB",
           ost.targetVersion[0] ? ost.targetVersion : "new",
           (unsigned long)(ost.received / 1024u),
           (unsigned long)((ost.total + 1023u) / 1024u));
  glassDrawText(bg, GLASS_FONT_SMALL, sub, CX, 326, G_DIM, 1);
}

static void drawPixelOta() {
  OtaStatus ost = otaGetStatus();
  if (ost.phase == OTA_REBOOTING) {
    drawDial(1.0f, true, P_GREEN);
    pt("UPDATED", CX, CY - 24, 3, P_GREEN);
    pt("rebooting...", CX, CY + 24, 2, P_DIM);
    return;
  }
  if (ost.phase == OTA_ERROR) {
    drawDial(1.0f, true, P_RED);
    pt("OTA FAILED", CX, CY - 24, 3, P_RED);
    pt(ost.errorMsg[0] ? ost.errorMsg : "retry", CX, CY + 24, 2, P_DIM);
    return;
  }
  drawDial((float)ost.percent / 100.0f, true, P_BLUE);
  pt(ost.phase == OTA_VERIFYING ? "VERIFYING" : "UPDATING", CX, 118, 2, P_BLUE);
  char pc[12];
  snprintf(pc, sizeof pc, "%u%%", (unsigned)ost.percent);
  pt(pc, CX, CY - 16, 4, P_WHITE);
  char sub[40];
  snprintf(sub, sizeof sub, "%lu / %lu KB",
           (unsigned long)(ost.received / 1024u),
           (unsigned long)((ost.total + 1023u) / 1024u));
  pt(sub, CX, 300, 2, P_DIM);
}

static void drawThreads(const Data &d);
static void drawModels(const Data &d);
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
  if (otaIsActive()) {
    if (cfg.glassUi && glassIsReady()) drawGlassOta();
    else drawPixelOta();
    return;
  }
  if (cfg.glassUi && glassIsReady()) {
    switch (screen) {
      case HOME: drawGlassHome(d); break;
      case BARS: drawGlassBars(d); break;
      case SETTINGS: drawGlassSettings(d); break;
      case SETUP: drawGlassSetup(); break;
      case VOICE: drawGlassVoice(); break;
      case THREADS: drawThreads(d); break;
      case MODELS: drawModels(d); break;
      case TLIST: drawGlassChatList(d); break;
      case DETAIL: drawDetail(); break;
      case PRS: drawGlassPrs(d); break;
      case BATTERY: drawGlassBattery(); break;
    }
    return;
  }
  switch (screen) {
    case HOME: drawHome(d); break;
    case BARS: drawBars(d); if (holdFrac >= 0) drawDial(holdFrac, true, P_WHITE); break;
    case SETTINGS: drawSettings(d); break;
    case SETUP: drawSetup(); break;
    case VOICE: drawVoice(); break;
    case THREADS: drawThreads(d); break;
    case MODELS: drawModels(d); break;
    case TLIST: drawChatList(d); break;
    case DETAIL: drawDetail(); break;
    case PRS: drawPrs(d); break;
    case BATTERY: drawGlassBattery(); break;
  }
}

static bool usesGlassFrame(Screen s) {
  return cfg.glassUi && glassIsReady() && s != DETAIL && s != THREADS && s != MODELS;
}

static void pushPage(const uint16_t *page);
static void drawStatic() {
  uint32_t t0 = micros();
  renderLayer();
  uint32_t t1 = micros();
  if (usesGlassFrame(screen) || (otaIsActive() && cfg.glassUi && glassIsReady())) {
    static Data gd;
    portENTER_CRITICAL(&dataMux);
    gd = data;
    portEXIT_CRITICAL(&dataMux);
    pushGlassFull(bg, glassParamsFor(gd, millis()));
    perfFlushUs = micros() - t1;
    perfStaticUs = micros() - t0;
    shownScreen = screen;
    forceFullFlush = false;
    return;
  }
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

// Screen off on battery ("low power"): touch is not polled (only the buttons wake us), mic is off.
// When BLE is connected to GlassCode we keep the radio alive so agent events ("waiting"/"done") can
// wake the screen; when disconnected on battery we stop advertising and light-sleep between button checks.
// The CST9217's own sleep command is never used: on this board its reset line does not bring it back,
// so it would stay deaf until the battery is disconnected. Left alone it idles in its own low-power scan.
static bool lowPower = false;
static uint32_t napUntilMs = 0;       // dev: "@@NAP <s>" naps even on USB power until then
static uint32_t napCount = 0, napGpio = 0;
static void enterLowPower() {
  if (lowPower) return;
  lowPower = true;
  battMon.persistIfNeeded(true);
  micPower(false);
  if (!bleIsConnected()) bleSetAdvertisingEnabled(false);
}
static void exitLowPower() {
  if (!lowPower) return;
  lowPower = false;
  bleSetAdvertisingEnabled(true);
  if (bleIsSubscribed()) bleSendLine("@@SYNC");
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

// ---------------------------------------------------------------- transport (USB serial / BLE)
static volatile bool vUpFailed = false;
static char vUpErr[48];

// USB is the transport while the dev serial bridge has been talking over it recently.
static bool useSerial() { return dataSrc == 1 && lastDataMs && millis() - lastDataMs < 60000; }

// Serial uploads run inline on the main loop: written from another task, HWCDC lost ~1% of the bytes
// (a 10 s dump from the loop arrives intact).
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

static void pumpBleVoiceAudio(bool flushAll) {
  if (!bleVoiceActive || !bleIsAudioSubscribed()) return;
  uint16_t mtu = bleMtu();
  size_t maxPayload = mtu > 15 ? (size_t)(mtu - 3) : 20;
  if (maxPayload > 240) maxPayload = 240;
  size_t maxNibbles = maxPayload > 8 ? maxPayload - 8 : 0;
  size_t chunkSamples = maxNibbles * 2;
  if (chunkSamples > 448) chunkSamples = 448;  // 28 ms @ 16 kHz -> 232-byte packet
  chunkSamples &= ~1u;
  if (chunkSamples < 16) return;

  uint8_t pkt[248];
  const int16_t *pcm = micData();
  int sentThisTick = 0;
  while (sentThisTick < (flushAll ? 16 : 3)) {
    size_t avail = micSamples();
    if (avail <= bleVoiceSentSamples) break;
    size_t rem = avail - bleVoiceSentSamples;
    if (!flushAll && rem < chunkSamples) break;
    size_t n = rem >= chunkSamples ? chunkSamples : (rem & ~1u);
    if (n < 2) break;
    size_t bytes = imaBuildAudioPacket(bleAdpcm, bleVoiceSession, bleVoiceSeq, pcm + bleVoiceSentSamples, n, pkt);
    if (!bleSendAudioPacket(pkt, bytes)) break;
    bleVoiceSeq++;
    bleVoiceSentSamples += n;
    sentThisTick++;
    if (flushAll) delay(2);
  }
}

static void startBleVoiceStream() {
  if (useSerial() || !bleIsSubscribed() || !bleIsAudioSubscribed()) {
    bleVoiceActive = false;
    return;
  }
  bleVoiceSession = (uint16_t)((bleVoiceSession % 60000) + 1);
  bleVoiceSeq = 0;
  bleVoiceSentSamples = 0;
  bleAdpcm.reset();
  bleVoiceActive = true;
  char cmd[96];
  if (voiceTo[0]) snprintf(cmd, sizeof cmd, "@@VSTART %u %s", (unsigned)bleVoiceSession, voiceTo);
  else snprintf(cmd, sizeof cmd, "@@VSTART %u", (unsigned)bleVoiceSession);
  bleSendLine(cmd);
}

static void finishBleVoiceStream(bool aborted) {
  if (!bleVoiceActive) return;
  if (!aborted) pumpBleVoiceAudio(true);
  char cmd[32];
  snprintf(cmd, sizeof cmd, aborted ? "@@VABORT %u" : "@@VEND %u", (unsigned)bleVoiceSession);
  bleSendLine(cmd);
  bleVoiceActive = false;
}

static void startVoiceUpload() {
  if (useSerial()) {
    serialUploadPending = true;  // done by the loop after this frame is drawn
    return;
  }
  if (bleVoiceActive) {
    finishBleVoiceStream(false);
    return;
  }
  snprintf(vUpErr, sizeof vUpErr, bleIsSubscribed() ? "BLE audio not ready" : "not linked to trine");
  vUpFailed = true;
}

static void sendTransportLine(const char *line) {
  if (useSerial()) {
    Serial.println(line);
  } else if (bleIsSubscribed()) {
    bleSendLine(line);
  }
}

static void voiceCtl(const char *kind, uint32_t id, const char *arg = "") {
  char buf[96];
  if (!strcmp(kind, "TARGET")) snprintf(buf, sizeof buf, "@@TARGET %s", arg ? arg : "latest");
  else if (arg && *arg) snprintf(buf, sizeof buf, "@@%s %lu %s", kind, (unsigned long)id, arg);
  else snprintf(buf, sizeof buf, "@@%s %lu", kind, (unsigned long)id);
  sendTransportLine(buf);
}

// Chat detail: sends "@@DETAIL <id> [limit]" over USB or BLE; trine/bridge answers with {"detail": ...}.
static uint32_t detReqMs = 0;
static int detLimit = 12;
static bool detLoadingOlder = false;
static void requestDetail() {
  detReqMs = millis();
  if (!detId[0]) return;
  char buf[96];
  if (detLimit > 12) snprintf(buf, sizeof buf, "@@DETAIL %s %d", detId, detLimit);
  else snprintf(buf, sizeof buf, "@@DETAIL %s", detId);
  sendTransportLine(buf);
}

static void triggerManualSync() {
  manualSyncMs = millis() ? millis() : 1;
  sendTransportLine("@@SYNC");
  dirty = true;
}

// ---- chat picker: choose which T3 chat / Bot voice messages go to
static const int PICK_X = 78, PICK_W = 304, PICK_H = 48, PICK_Y0 = 84, PICK_PITCH = 54, PICK_ROWS = 5;
static const int PICK_FIXED = 3;  // "bot", "latest", "new"
static int pickCount() { int n; portENTER_CRITICAL(&dataMux); n = data.nThr + PICK_FIXED; portEXIT_CRITICAL(&dataMux); return n; }
static int maxPickScroll() { int m = pickCount() - PICK_ROWS; return m > 0 ? m : 0; }

static void drawThreads(const Data &d) {
  pt("SEND TO", CX, 50, 2, P_WHITE);
  int total = d.nThr + PICK_FIXED;
  if (thrScroll > maxPickScroll()) thrScroll = maxPickScroll();
  for (int r = 0; r < PICK_ROWS; r++) {
    int idx = thrScroll + r;
    if (idx >= total) break;
    int y = PICK_Y0 + r * PICK_PITCH;
    const Data::Thr *th = idx >= PICK_FIXED ? &d.thr[idx - PICK_FIXED] : nullptr;
    bool selected = idx == 0 ? (!strcmp(d.target, "bot") || !strncmp(d.target, "bot:", 4))
                  : idx == 1 ? !strcmp(d.target, "latest")
                  : idx == 2 ? !strcmp(d.target, "new")
                  : !strcmp(d.target, th->id);
    cv->fillRect(PICK_X, y, PICK_W, PICK_H, P_TRACK);
    cv->fillRect(PICK_X, y, 5, PICK_H, selected ? P_GREEN : idx == 0 ? P_ORANGE : idx == 2 ? P_BLUE : P_DIM);
    char t[96];
    if (idx == 0) snprintf(t, sizeof t, "Default Bot (trine)");
    else if (idx == 1) snprintf(t, sizeof t, "Latest chat (auto)");
    else if (idx == 2) snprintf(t, sizeof t, "+ 新しいチャット");
    else fitLine(th->title[0] ? th->title : "(untitled)", PICK_W - (th->run ? 76 : 26), t, sizeof t);
    jt(t, PICK_X + 14, y + 6, selected ? P_WHITE : P_DIM);
    if (th) {
      char meta[56] = "";
      if (th->env[0] && th->proj[0]) snprintf(meta, sizeof meta, "%s · %s", th->env, th->proj);
      else if (th->env[0]) snprintf(meta, sizeof meta, "%s", th->env);
      else if (th->proj[0]) snprintf(meta, sizeof meta, "%s", th->proj);
      if (meta[0]) {
        char mf[64];
        fitLine(meta, PICK_W - 26, mf, sizeof mf);
        jt(mf, PICK_X + 14, y + 26, P_DIM);
      }
      if (th->run) jt("作業中", PICK_X + PICK_W - 52, y + 6, P_ORANGE);
    } else if (idx == 0) {
      jt("trine設定のBotへ送信", PICK_X + 14, y + 26, P_DIM);
    }
  }
  if (total > PICK_ROWS) {  // scroll bar
    int th = PICK_ROWS * PICK_PITCH - 6;
    cv->fillRect(PICK_X + PICK_W + 6, PICK_Y0, 4, th, P_TRACK);
    int h = th * PICK_ROWS / total;
    if (h < 12) h = 12;
    cv->fillRect(PICK_X + PICK_W + 6, PICK_Y0 + (th - h) * thrScroll / maxPickScroll(), 4, h, P_DIM);
  }
  pt("tap to choose", CX, 396, 2, P_DIM);
}

static void pickTap(int x, int y) {
  if (x < PICK_X || x > PICK_X + PICK_W) return;
  int row = (y - PICK_Y0) / PICK_PITCH;
  if (y < PICK_Y0 || row < 0 || row >= PICK_ROWS || (y - PICK_Y0) % PICK_PITCH > PICK_H) return;
  int idx = thrScroll + row;
  char id[68];
  portENTER_CRITICAL(&dataMux);
  if (idx <= 0) strlcpy(id, "bot", sizeof id);
  else if (idx == 1) strlcpy(id, "latest", sizeof id);
  else if (idx == 2) strlcpy(id, "new", sizeof id);
  else if (idx - PICK_FIXED < data.nThr) strlcpy(id, data.thr[idx - PICK_FIXED].id, sizeof id);
  else id[0] = 0;
  if (id[0]) {
    strlcpy(data.target, id, sizeof data.target);
    if (!strcmp(id, "bot")) strlcpy(data.targetName, "Bot", sizeof data.targetName);
    else if (!strcmp(id, "latest")) strlcpy(data.targetName, "Latest", sizeof data.targetName);
    else if (!strcmp(id, "new")) strlcpy(data.targetName, "New chat", sizeof data.targetName);
    else strlcpy(data.targetName, data.thr[idx - PICK_FIXED].title, sizeof data.targetName);
  }
  portEXIT_CRITICAL(&dataMux);
  if (!id[0]) return;
  voiceCtl("TARGET", 0, id);
  screen = threadsReturn;
  forceFullFlush = true;
  dirty = true;
}

// ---- model picker: choose which model runs Tama3code voice prompts
static const int MDL_FIXED = 2;  // "auto", "thread"
static int modelPickCount() { int n; portENTER_CRITICAL(&dataMux); n = data.nMdl + MDL_FIXED; portEXIT_CRITICAL(&dataMux); return n; }
static int maxModelScroll() { int m = modelPickCount() - PICK_ROWS; return m > 0 ? m : 0; }

static void drawModels(const Data &d) {
  pt("MODEL", CX, 50, 2, P_WHITE);
  int total = d.nMdl + MDL_FIXED;
  if (mdlScroll > maxModelScroll()) mdlScroll = maxModelScroll();
  for (int r = 0; r < PICK_ROWS; r++) {
    int idx = mdlScroll + r;
    if (idx >= total) break;
    int y = PICK_Y0 + r * PICK_PITCH;
    const Data::Mdl *m = idx >= MDL_FIXED ? &d.models[idx - MDL_FIXED] : nullptr;
    bool selected = idx == 0 ? !strcmp(d.model, "auto")
                  : idx == 1 ? !strcmp(d.model, "thread")
                  : !strcmp(d.model, m->id);
    cv->fillRect(PICK_X, y, PICK_W, PICK_H, P_TRACK);
    cv->fillRect(PICK_X, y, 5, PICK_H, selected ? P_GREEN : idx == 0 ? P_ORANGE : P_BLUE);
    char t[96];
    if (idx == 0) {
      snprintf(t, sizeof t, "Auto (Best headroom)");
      jt(t, PICK_X + 14, y + 6, selected ? P_WHITE : P_DIM);
      jt("余裕ある主力モデルを自動選択", PICK_X + 14, y + 26, P_DIM);
    } else if (idx == 1) {
      snprintf(t, sizeof t, "Thread default");
      jt(t, PICK_X + 14, y + 6, selected ? P_WHITE : P_DIM);
      jt("送信先の既定モデルを維持", PICK_X + 14, y + 26, P_DIM);
    } else {
      bool hasRem = m->rem >= 0;
      fitLine(m->label[0] ? m->label : m->id, PICK_W - (hasRem ? 72 : 24), t, sizeof t);
      jt(t, PICK_X + 14, y + 14, selected ? P_WHITE : P_DIM);
      if (hasRem) {
        char rb[12];
        snprintf(rb, sizeof rb, "%d%%", (int)m->rem);
        pt(rb, PICK_X + PICK_W - 10, y + 16, 2, leftColor((float)m->rem), 2);
      }
    }
  }
  if (total > PICK_ROWS) {
    int th = PICK_ROWS * PICK_PITCH - 6;
    cv->fillRect(PICK_X + PICK_W + 6, PICK_Y0, 4, th, P_TRACK);
    int h = th * PICK_ROWS / total;
    if (h < 12) h = 12;
    cv->fillRect(PICK_X + PICK_W + 6, PICK_Y0 + (th - h) * mdlScroll / maxModelScroll(), 4, h, P_DIM);
  }
  pt("tap to choose", CX, 396, 2, P_DIM);
}

static void modelTap(int x, int y) {
  if (x < PICK_X || x > PICK_X + PICK_W) return;
  int row = (y - PICK_Y0) / PICK_PITCH;
  if (y < PICK_Y0 || row < 0 || row >= PICK_ROWS || (y - PICK_Y0) % PICK_PITCH > PICK_H) return;
  int idx = mdlScroll + row;
  char id[68];
  portENTER_CRITICAL(&dataMux);
  if (idx <= 0) {
    strlcpy(id, "auto", sizeof id);
    strlcpy(data.modelName, "Auto", sizeof data.modelName);
  } else if (idx == 1) {
    strlcpy(id, "thread", sizeof id);
    strlcpy(data.modelName, "Thread", sizeof data.modelName);
  } else if (idx - MDL_FIXED < data.nMdl) {
    strlcpy(id, data.models[idx - MDL_FIXED].id, sizeof id);
    strlcpy(data.modelName, data.models[idx - MDL_FIXED].label, sizeof data.modelName);
  } else {
    id[0] = 0;
  }
  if (id[0]) strlcpy(data.model, id, sizeof data.model);
  portEXIT_CRITICAL(&dataMux);
  if (!id[0]) return;
  char cmd[80];
  snprintf(cmd, sizeof cmd, "@@MODEL %s", id);
  sendTransportLine(cmd);
  screen = SETTINGS;
  forceFullFlush = true;
  dirty = true;
}

// ---- chat list (swipe in from the right) -> one chat's recent messages
static int listScroll = 0, prScroll = 0;
static int maxScroll(int n, int rows) { return n > rows ? n - rows : 0; }
static void drawScrollBar(int x, int y0, int h, int scroll, int total, int rows) {
  if (total <= rows) return;
  cv->fillRect(x, y0, 4, h, P_TRACK);
  int bh = h * rows / total;
  if (bh < 12) bh = 12;
  cv->fillRect(x, y0 + (h - bh) * scroll / maxScroll(total, rows), 4, bh, P_DIM);
}
static bool runningSt(const char *s) {
  return !strcmp(s, "running") || !strcmp(s, "preparing") || !strcmp(s, "queued") || !strcmp(s, "starting") || !strcmp(s, "waiting") || !strcmp(s, "run") || !strcmp(s, "wait");
}

static const int CLIST_X = 78, CLIST_W = 304, CLIST_H = 50, CLIST_Y0 = 84, CLIST_PITCH = 56, CLIST_ROWS = 5;
static void drawChatList(const Data &d) {
  bool syncing = manualSyncMs && millis() - manualSyncMs < 2000;
  pt("CHATS", CX - 26, 50, 2, P_WHITE);
  cv->fillRect(284, 45, 72, 26, P_TRACK);
  cv->drawRect(284, 45, 72, 26, syncing ? P_GREEN : P_DIM);
  pt(syncing ? "SYNC.." : "SYNC", 320, 51, 2, syncing ? P_GREEN : P_BLUE);
  if (!d.nThr) { pt(linkFresh() ? "no chats" : "no link", CX, CY - 7, 2, P_DIM); return; }
  if (listScroll > maxScroll(d.nThr, CLIST_ROWS)) listScroll = maxScroll(d.nThr, CLIST_ROWS);
  for (int r = 0; r < CLIST_ROWS; r++) {
    int idx = listScroll + r;
    if (idx >= d.nThr) break;
    const Data::Thr &th = d.thr[idx];
    int y = CLIST_Y0 + r * CLIST_PITCH;
    bool isWait = !strcmp(th.st, "wait") || !strcmp(th.st, "waiting");
    bool isFail = !strcmp(th.st, "fail") || !strcmp(th.st, "failed");
    uint16_t accent = isWait ? P_YELLOW : isFail ? P_RED : th.run ? P_ORANGE : P_DIM;
    cv->fillRect(CLIST_X, y, CLIST_W, CLIST_H, P_TRACK);
    cv->fillRect(CLIST_X, y, 5, CLIST_H, accent);
    const char *badge = isWait ? "待機" : isFail ? "失敗" : th.run ? "作業中" : "";
    int badgeW = badge[0] ? (!strcmp(badge, "作業中") ? 54 : 38) : 0;
    char t[160];
    fitLine(th.title[0] ? th.title : "(untitled)", CLIST_W - 22 - badgeW, t, sizeof t);
    jt(t, CLIST_X + 14, y + 5, P_WHITE);
    if (badge[0]) jt(badge, CLIST_X + CLIST_W - badgeW - 4, y + 5, accent);
    int ageW = th.age[0] ? (int)strlen(th.age) * 8 + 12 : 0;
    char meta[64] = "";
    if (th.env[0] && th.proj[0]) snprintf(meta, sizeof meta, "%s · %s", th.env, th.proj);
    else if (th.env[0]) snprintf(meta, sizeof meta, "%s", th.env);
    else if (th.proj[0]) snprintf(meta, sizeof meta, "%s", th.proj);
    if (meta[0]) {
      char mf[80];
      fitLine(meta, CLIST_W - 24 - ageW, mf, sizeof mf);
      jt(mf, CLIST_X + 14, y + 27, P_DIM);
    }
    if (th.age[0]) pt(th.age, CLIST_X + CLIST_W - 8, y + 31, 1, P_DIM, 2);
  }
  drawScrollBar(CLIST_X + CLIST_W + 6, CLIST_Y0, CLIST_ROWS * CLIST_PITCH - 6, listScroll, d.nThr, CLIST_ROWS);
  pt("tap / pull down to sync", CX, 396, 1, P_DIM);
}

static const int D_X = 78, D_W = 304, D_MAXL = 320;
static Detail detShown;  // the copy being drawn (loop only)
static uint32_t detShownVer = 0;
static char detTitleHint[112] = "";  // from the list, until the detail arrives
static int dStart[D_MAXL], dLen[D_MAXL];
static uint8_t dKind[D_MAXL];  // 0 agent, 1 user, 2 gap, 3 "load older" button row
static int dN = 0, dScroll = 0;
static bool detHasSubMeta() { return detShown.model[0] || detShown.branch[0]; }
static int detVisibleRows() { return detHasSubMeta() ? 11 : 12; }
static int detBodyY() { return detHasSubMeta() ? 122 : 104; }
static int maxDetScroll() { return maxScroll(dN, detVisibleRows()); }

static void wrapDetail() {
  int prevN = dN;
  bool atEnd = (dN == 0 || dScroll >= maxDetScroll()) && !detLoadingOlder;
  int n = 0;
  if (detShown.more && detLimit < 36 && n < D_MAXL - 1) {
    dStart[n] = 0; dLen[n] = 0; dKind[n] = 3; n++;
  }
  for (int i = 0; i < detShown.n && n < D_MAXL - 1; i++) {
    if (n && dKind[n - 1] != 3) { dStart[n] = 0; dLen[n] = 0; dKind[n] = 2; n++; }
    int k = wrapText(detShown.text + detShown.off[i], D_W - 10, dStart + n, dLen + n, D_MAXL - n);
    for (int j = 0; j < k; j++) { dStart[n + j] += detShown.off[i]; dKind[n + j] = detShown.user[i]; }
    n += k;
  }
  dN = n;
  if (detLoadingOlder) {
    detLoadingOlder = false;
    int added = dN - prevN;
    dScroll = added > 0 ? constrain(added > 2 ? added - 2 : 0, 0, maxDetScroll()) : 0;
  } else if (atEnd || dScroll > maxDetScroll()) {
    dScroll = maxDetScroll();
  }
}

static void loadOlderDetail() {
  if (!detShown.more || detLimit >= 36 || detLoadingOlder) return;
  detLoadingOlder = true;
  detLimit += 12;
  if (detLimit > 36) detLimit = 36;
  requestDetail();
  dirty = true;
}

static void openDetail(const char *id, const char *title) {
  strlcpy(detId, id, sizeof detId);
  u8cpy(detTitleHint, title, sizeof detTitleHint);
  detLimit = 12;
  detLoadingOlder = false;
  detShown.id[0] = 0;
  detShown.env[0] = 0;
  detShown.proj[0] = 0;
  detShown.branch[0] = 0;
  detShown.model[0] = 0;
  detShown.more = 0;
  detShown.tot = 0;
  detShownVer = detVersion - 1;  // pick up a cached copy of this chat at once
  dN = 0;
  dScroll = 0;
  screen = DETAIL;
  forceFullFlush = true;
  dirty = true;
  requestDetail();
}

static const int GLIST_X = 114, GLIST_W = 238, GLIST_H = 46, GLIST_Y0 = 122, GLIST_PITCH = 52, GLIST_ROWS = 4;
static const int GPR_X = 114, GPR_W = 238, GPR_H = 46, GPR_Y0 = 122, GPR_PITCH = 52, GPR_ROWS = 4;

static void chatListTap(int x, int y) {
  // Header SYNC button hit test (Pixel & Glass)
  if (!cfg.glassUi && y >= 40 && y <= 78 && x >= 276 && x <= 368) {
    triggerManualSync();
    return;
  }
  if (cfg.glassUi && y >= 86 && y <= 118 && x >= 260 && x <= 350) {
    triggerManualSync();
    return;
  }
  int lx = cfg.glassUi ? GLIST_X : CLIST_X;
  int lw = cfg.glassUi ? GLIST_W : CLIST_W;
  int lh = cfg.glassUi ? GLIST_H : CLIST_H;
  int ly0 = cfg.glassUi ? GLIST_Y0 : CLIST_Y0;
  int lp = cfg.glassUi ? GLIST_PITCH : CLIST_PITCH;
  int lrows = cfg.glassUi ? GLIST_ROWS : CLIST_ROWS;
  if (x < lx || x > lx + lw) return;
  int row = (y - ly0) / lp;
  if (y < ly0 || row < 0 || row >= lrows || (y - ly0) % lp > lh) return;
  int idx = listScroll + row;
  char id[64], title[112];
  portENTER_CRITICAL(&dataMux);
  bool ok = idx < data.nThr;
  if (ok) { strlcpy(id, data.thr[idx].id, sizeof id); strlcpy(title, data.thr[idx].title, sizeof title); }
  portEXIT_CRITICAL(&dataMux);
  if (ok) openDetail(id, title);
}

static void detailTap(int x, int y) {
  if (dN <= 0 || dScroll != 0 || dKind[0] != 3) return;
  int bodyY = detBodyY();
  if (x >= D_X && x <= D_X + D_W && y >= bodyY - 4 && y <= bodyY + JP_LINE_H + 8) {
    loadOlderDetail();
  }
}

// Borderless full-circle chat detail view (no outer glass/gauge ring so messages have maximum room).
static void drawDetail() {
  bool have = detShown.id[0] && !strcmp(detShown.id, detId);
  const char *title = have && detShown.title[0] ? detShown.title : detTitleHint;
  bool isWait = have && (!strcmp(detShown.st, "waiting") || !strcmp(detShown.st, "wait"));
  bool run = have && runningSt(detShown.st);
  bool failed = have && (!strcmp(detShown.st, "failed") || !strcmp(detShown.st, "fail"));
  bool done = have && (!strcmp(detShown.st, "completed") || !strcmp(detShown.st, "done"));

  // Top safe strip (y=50, safe width ~244 px -> x=112..354): environment/project + status pill
  char topMeta[72] = "";
  if (have && detShown.env[0] && detShown.proj[0]) snprintf(topMeta, sizeof topMeta, "%s · %s", detShown.env, detShown.proj);
  else if (have && detShown.env[0]) snprintf(topMeta, sizeof topMeta, "%s", detShown.env);
  else if (have && detShown.proj[0]) snprintf(topMeta, sizeof topMeta, "%s", detShown.proj);
  else snprintf(topMeta, sizeof topMeta, "CHAT");

  const char *stLbl = isWait ? "待機" : run ? "作業中" : failed ? "失敗" : done ? "完了" : "";
  uint16_t stCol = isWait ? P_YELLOW : run ? P_ORANGE : failed ? P_RED : done ? P_GREEN : P_DIM;
  int stW = stLbl[0] ? (!strcmp(stLbl, "作業中") ? 54 : 38) : 0;
  char topFit[96];
  fitLine(topMeta, 240 - stW, topFit, sizeof topFit);
  jt(topFit, 112, 50, P_BLUE);
  if (stLbl[0]) jt(stLbl, 354 - stW, 50, stCol);

  // Title line (y=72, safe width ~290 px -> x=88..378)
  char t[200];
  fitLine(title[0] ? title : "(untitled)", 290, t, sizeof t);
  jt(t, 88, 72, RGB565(242, 246, 255));

  // Optional model / branch line (y=94, safe width ~304 px -> x=78..382)
  bool hasSub = have && detHasSubMeta();
  if (hasSub) {
    char sub[96] = "";
    if (detShown.model[0] && detShown.branch[0]) snprintf(sub, sizeof sub, "%s · %s", detShown.model, detShown.branch);
    else if (detShown.model[0]) snprintf(sub, sizeof sub, "%s", detShown.model);
    else snprintf(sub, sizeof sub, "%s", detShown.branch);
    char subFit[112];
    fitLine(sub, D_W, subFit, sizeof subFit);
    jt(subFit, D_X, 94, P_DIM);
  }

  int ruleY = hasSub ? 115 : 97;
  int bodyY = detBodyY();
  int visRows = detVisibleRows();
  cv->drawFastHLine(D_X, ruleY, D_W, P_TRACK);

  if (!have) { pt("loading...", CX, CY - 7, 2, P_DIM); return; }
  if (detShown.err[0]) { fitLine(detShown.err, D_W, t, sizeof t); jt(t, D_X, CY - 10, P_RED); return; }
  if (!dN) { pt("no messages", CX, CY - 7, 2, P_DIM); return; }

  static const uint16_t P_USER = RGB565(250, 218, 190);
  static const uint16_t P_USER_BG = RGB565(32, 23, 18);
  static const uint16_t P_AGENT = RGB565(232, 238, 248);
  if (dScroll > maxDetScroll()) dScroll = maxDetScroll();
  for (int r = 0; r < visRows; r++) {
    int li = dScroll + r;
    if (li >= dN) break;
    int y = bodyY + r * JP_LINE_H;
    if (dKind[li] == 3) {
      cv->fillRect(D_X, y - 1, D_W, JP_LINE_H, P_TRACK);
      cv->drawRect(D_X, y - 1, D_W, JP_LINE_H, detLoadingOlder ? P_GREEN : P_BLUE);
      jtc(detLoadingOlder ? "過去の履歴を読み込み中..." : "↑ さらに上の履歴を読み込む", CX, y + 2, detLoadingOlder ? P_GREEN : P_BLUE);
      continue;
    }
    if (dKind[li] == 2) {
      cv->drawFastHLine(D_X + 12, y + JP_LINE_H / 2, D_W - 24, RGB565(18, 22, 30));
      continue;
    }
    char line[160];
    int l = dLen[li] < 159 ? dLen[li] : 159;
    memcpy(line, detShown.text + dStart[li], l);
    line[l] = 0;
    if (dKind[li] == 1) {
      cv->fillRect(D_X, y - 1, D_W, JP_LINE_H, P_USER_BG);
      cv->fillRect(D_X, y - 1, 3, JP_LINE_H, P_ORANGE);
      jt(line, D_X + 8, y + 1, P_USER);
    } else {
      jt(line, D_X + 2, y + 1, P_AGENT);
    }
  }
  drawScrollBar(D_X + D_W + 6, bodyY, visRows * JP_LINE_H, dScroll, dN, visRows);
  if (pttHeld) jtc("● 録音中... 離して送信", CX, 390, P_ORANGE);
  else jtc("下ボタン長押しでこのチャットに話す", CX, 390, P_DIM);
}

// ---- open pull requests (swipe in from the left)
static const int PR_X = 78, PR_W = 304, PR_Y0 = 84, PR_PITCH = 56, PR_H = 50, PR_ROWS = 5;
static void drawPrs(const Data &d) {
  pt("PULL REQUESTS", CX, 50, 2, P_WHITE);
  if (!d.nPr) { pt(linkFresh() ? "no open PRs" : "no link", CX, CY - 7, 2, P_DIM); return; }
  if (prScroll > maxScroll(d.nPr, PR_ROWS)) prScroll = maxScroll(d.nPr, PR_ROWS);
  for (int r = 0; r < PR_ROWS; r++) {
    int idx = prScroll + r;
    if (idx >= d.nPr) break;
    const Data::Pr &p = d.prs[idx];
    int y = PR_Y0 + r * PR_PITCH;
    const char *word = p.conflict ? "conflict" : !strcmp(p.chk, "failing") ? "CI fail" : !strcmp(p.chk, "pending") ? "CI ..." : !strcmp(p.chk, "passing") ? "CI ok" : !strcmp(p.chk, "draft") ? "draft" : "";
    uint16_t c = p.conflict || !strcmp(p.chk, "failing") ? P_RED : !strcmp(p.chk, "pending") ? P_YELLOW : !strcmp(p.chk, "passing") ? P_GREEN : P_DIM;
    cv->fillRect(PR_X, y, PR_W, PR_H, P_TRACK);
    cv->fillRect(PR_X, y, 5, PR_H, c);
    char t[200], m[48];
    fitLine(p.title, PR_W - 22, t, sizeof t);
    jt(t, PR_X + 14, y + 5, P_WHITE);
    snprintf(m, sizeof m, "%s #%u%s", p.repo, (unsigned)p.num, p.review ? "  review" : "");
    fitLine(m, PR_W - 92, t, sizeof t);
    jt(t, PR_X + 14, y + 27, P_DIM);
    if (word[0]) jt(word, PR_X + PR_W - 68, y + 27, c);
  }
  drawScrollBar(PR_X + PR_W + 6, PR_Y0, PR_ROWS * PR_PITCH - 6, prScroll, d.nPr, PR_ROWS);
}

static void drawGlassChatList(const Data &d) {
  bool syncing = manualSyncMs && millis() - manualSyncMs < 2000;
  glassDrawText(bg, GLASS_FONT_SMALL, "CHATS", CX - 28, 102, G_DIM, 1);
  glassDrawPill(bg, 266, 86, 68, 24, 10, G_PILL, syncing ? G_MINT : G_BLUE, 170);
  glassDrawTextCentered(bg, GLASS_FONT_SMALL, syncing ? "..." : "Sync", 300, 98, syncing ? G_MINT : G_WHITE);
  if (!d.nThr) {
    glassDrawTextCentered(bg, GLASS_FONT_TITLE, linkFresh() ? "No chats" : "Offline", CX, CY, G_DIM);
    return;
  }
  if (listScroll > maxScroll(d.nThr, GLIST_ROWS)) listScroll = maxScroll(d.nThr, GLIST_ROWS);
  for (int r = 0; r < GLIST_ROWS; r++) {
    int idx = listScroll + r;
    if (idx >= d.nThr) break;
    const Data::Thr &th = d.thr[idx];
    int y = GLIST_Y0 + r * GLIST_PITCH;
    bool isWait = !strcmp(th.st, "wait") || !strcmp(th.st, "waiting");
    bool isFail = !strcmp(th.st, "fail") || !strcmp(th.st, "failed");
    uint16_t dotC = isWait ? G_AMBER : isFail ? G_CORAL : th.run ? G_BLUE : G_DIM;
    glassDrawPill(bg, GLIST_X, y, GLIST_W, GLIST_H, 12, th.run ? G_PILL_HI : G_PILL,
                  th.run || isWait || isFail ? dotC : G_BORDER, 150);
    glassDrawDot(bg, (float)(GLIST_X + 12), (float)(y + 15), 3.2f, dotC);
    char t[160];
    fitLine(th.title[0] ? th.title : "(untitled)", GLIST_W - (th.run ? 72 : 28), t, sizeof t);
    jt(t, GLIST_X + 22, y + 4, G_WHITE);
    if (th.run) jt(isWait ? "待機" : "作業中", GLIST_X + GLIST_W - (isWait ? 38 : 50), y + 4, dotC);
    int ageW = th.age[0] ? (int)strlen(th.age) * 8 + 10 : 0;
    char meta[56] = "";
    if (th.env[0] && th.proj[0]) snprintf(meta, sizeof meta, "%s · %s", th.env, th.proj);
    else if (th.env[0]) snprintf(meta, sizeof meta, "%s", th.env);
    else if (th.proj[0]) snprintf(meta, sizeof meta, "%s", th.proj);
    if (meta[0]) {
      char mf[64];
      fitLine(meta, GLIST_W - 28 - ageW, mf, sizeof mf);
      jt(mf, GLIST_X + 22, y + 24, G_DIM);
    }
    if (th.age[0]) pt(th.age, GLIST_X + GLIST_W - 8, y + 28, 1, G_DIM, 2);
  }
  glassDrawText(bg, GLASS_FONT_SMALL, "Tap to open", CX, 348, G_DIM, 1);
}

static void drawGlassPrs(const Data &d) {
  glassDrawText(bg, GLASS_FONT_SMALL, "PULL REQUESTS", CX, 102, G_DIM, 1);
  if (!d.nPr) {
    glassDrawTextCentered(bg, GLASS_FONT_TITLE, linkFresh() ? "No open PRs" : "Offline", CX, CY, G_DIM);
    return;
  }
  if (prScroll > maxScroll(d.nPr, GPR_ROWS)) prScroll = maxScroll(d.nPr, GPR_ROWS);
  for (int r = 0; r < GPR_ROWS; r++) {
    int idx = prScroll + r;
    if (idx >= d.nPr) break;
    const Data::Pr &p = d.prs[idx];
    int y = GPR_Y0 + r * GPR_PITCH;
    const char *word = p.conflict ? "conflict" : !strcmp(p.chk, "failing") ? "CI fail" : !strcmp(p.chk, "pending") ? "CI ..." : !strcmp(p.chk, "passing") ? "CI ok" : !strcmp(p.chk, "draft") ? "draft" : "";
    uint16_t c = p.conflict || !strcmp(p.chk, "failing") ? G_CORAL : !strcmp(p.chk, "pending") ? G_AMBER : !strcmp(p.chk, "passing") ? G_MINT : G_DIM;
    glassDrawPill(bg, GPR_X, y, GPR_W, GPR_H, 12, G_PILL, c, 150);
    char t[200], m[48];
    fitLine(p.title, GPR_W - 22, t, sizeof t);
    jt(t, GPR_X + 12, y + 5, G_WHITE);
    snprintf(m, sizeof m, "%s #%u%s", p.repo, (unsigned)p.num, p.review ? " rev" : "");
    fitLine(m, GPR_W - 80, t, sizeof t);
    jt(t, GPR_X + 12, y + 25, G_DIM);
    if (word[0]) jt(word, GPR_X + GPR_W - 60, y + 25, c);
  }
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
    pmu.setIrqLevelTime(XPOWERS_AXP2101_IRQ_TIME_1S);  // long press = 1 s (power-off stays at 6 s)
    pmu.clearIrqStatus();
    pmu.enableIRQ(XPOWERS_AXP2101_PKEY_SHORT_IRQ | XPOWERS_AXP2101_PKEY_LONG_IRQ | XPOWERS_AXP2101_PKEY_POSITIVE_IRQ | XPOWERS_AXP2101_PKEY_NEGATIVE_IRQ);
  } else Serial.println("PMU not found");
  battMon.begin(&pmu, pmuOk);

  Serial.printf("mic: %s\n", micBegin() ? "ok" : "FAILED");
  if (!gfx->begin(80000000)) Serial.println("gfx begin failed");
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
  bandBuf = (uint16_t *)malloc(W * 8 * 2);   // internal RAM: pushed with DMA
  bandBuf2 = (uint16_t *)malloc(W * 8 * 2);  // second ping-pong buffer for Core 0 parallel rendering
  initGlassWorker();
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
  Serial.printf("glass: %s (theme=%s)\n", glassInit() ? "ok" : "FAILED", cfg.glassUi ? "Glass" : "Pixel");
  lastActiveMs = millis();
  bleInit();
  otaMarkAppValid();
  Serial.printf("fw: v%s hw=%s ota=%d slot=%s\n", TAMA_FW_VERSION, TAMA_HW_VARIANT, (int)otaIsSupported(), otaRunningSlot());
}

static void goHome() { screen = HOME; dirty = true; }
// The voice flow is over: back to where it started (a chat's detail view shows the new message).
static void endVoice() {
  if (bleVoiceActive) finishBleVoiceStream(true);
  vs = V_NONE;
  vText[0] = 0;
  vPartial[0] = 0;
  voiceCancelDrag = 0.0f;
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
    case BARS: return dir == 1 ? HOME : BARS;  // horizontal swipes page through usage bars instead of leaving
    case TLIST: return dir == 3 ? HOME : TLIST;
    case DETAIL: return dir == 3 ? TLIST : DETAIL;
    case PRS: return dir == 2 ? HOME : PRS;
    case SETTINGS: return dir == 4 ? HOME : SETTINGS;
    case BATTERY: return dir == 4 ? HOME : dir == 1 ? SETTINGS : BATTERY;
    default: return screen;
  }
}
static void prepareScreen(Screen to) {  // a screen entered by a swipe starts at its top
  if (to == TLIST && screen != DETAIL) listScroll = 0;
  if (to == PRS) prScroll = 0;
  if (to == SETTINGS) setScroll = 0;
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

static bool slideUsesGlass(Screen from, Screen to) {
  return usesGlassFrame(from) && usesGlassFrame(to);
}

// Send a frame in 8-row bands, each as wide as its widest row inside the glass (the corners outside
// the round glass are never sent; the band's row nearest the centre is its widest).
static void pushSlideFrame(int px) {
  if (slideUsesGlass(slide.from, slide.to)) {
    // Portal-clipped slide: ONLY updates the inner circular aperture (r <= 162, ~82K px -> ~16-20 ms
    // = 50-60 FPS!) while the glowing Liquid Glass outer ring stays crisp & untouched with ZERO overlap!
    int yMin = (CY - SLIDE_PORTAL_R) & ~1;
    int yMax = (CY + SLIDE_PORTAL_R + 1) & ~1;
    if (yMin < 0) yMin = 0;
    if (yMax > H) yMax = H;
    struct Strip { int x0, y0, w, h; };
    Strip strips[48];
    int n = 0;
    for (int y = yMin; y < yMax; y += 10) {
      int y1 = y + 10 < yMax ? y + 10 : yMax;
      int yc = CY < y ? y : CY >= y1 ? y1 - 1 : CY;
      int x0, x1;
      glassPortalSpan(yc, x0, x1);
      int w = x1 - x0;
      if (w > 0 && n < 48) strips[n++] = {x0, y, w, y1 - y};
    }
    if (!gwReady) {
      for (int i = 0; i < n; i++) {
        glassRenderSlideBand(strips[i].y0, strips[i].h, strips[i].x0, strips[i].w,
                             pageA, pageB, slide.axis, slide.sign, px, bandBuf);
        gfx->draw16bitBeRGBBitmap(strips[i].x0, strips[i].y0, bandBuf, strips[i].w, strips[i].h);
      }
      return;
    }
    if (n > 0) {
      uint16_t *bufs[2] = {bandBuf, bandBuf2};
      gwJob = {1, strips[0].y0, strips[0].h, strips[0].x0, strips[0].w, pageA, pageB, slide.axis, slide.sign, px, bufs[0], {}};
      xSemaphoreGive(gwStartSem);
      for (int i = 0; i < n; i++) {
        xSemaphoreTake(gwDoneSem, portMAX_DELAY);
        uint16_t *readyBuf = bufs[i & 1];
        if (i + 1 < n) {
          gwJob = {1, strips[i + 1].y0, strips[i + 1].h, strips[i + 1].x0, strips[i + 1].w, pageA, pageB, slide.axis, slide.sign, px, bufs[(i + 1) & 1], {}};
          xSemaphoreGive(gwStartSem);
        }
        gfx->draw16bitBeRGBBitmap(strips[i].x0, strips[i].y0, readyBuf, strips[i].w, strips[i].h);
      }
    }
    return;
  }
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
static void toPortalBeOrder(uint16_t *dst, const uint16_t *src) {
  // Byte-swap only the circular slide portal + margin rows (~1.5 ms instead of 20 ms full screen!).
  int yMin = (CY - SLIDE_PORTAL_R - 4) & ~1;
  int yMax = (CY + SLIDE_PORTAL_R + 4) & ~1;
  if (yMin < 0) yMin = 0;
  if (yMax > H) yMax = H;
  memset(dst, 0, (size_t)yMin * W * 2);
  for (int y = yMin; y < yMax; y++) {
    int x0, x1;
    glassPortalSpan(y, x0, x1);
    uint16_t *dRow = dst + y * W;
    const uint16_t *sRow = src + y * W;
    if (x0 > 0) memset(dRow, 0, (size_t)x0 * 2);
    for (int x = x0; x < x1; x++) dRow[x] = __builtin_bswap16(sRow[x]);
    if (x1 < W) memset(dRow + x1, 0, (size_t)(W - x1) * 2);
  }
  if (yMax < H) memset(dst + yMax * W, 0, (size_t)(H - yMax) * W * 2);
}

static void prerenderSlide(Screen to) {
  Screen from = screen;
  if (slideUsesGlass(from, to)) {
    uint32_t c0 = micros();
    toPortalBeOrder(pageA, bg);  // pre-byteswapped BE for 50-60 FPS memcpy slides!
    prepareScreen(to);
    screen = to;
    uint32_t r0 = micros();
    renderLayer();
    perfRenderUs = micros() - r0;
    toPortalBeOrder(pageB, bg);
    perfCapUs = micros() - c0 - perfRenderUs;
    screen = from;
    preTo = to;
    preReady = true;
    dirty = true;
    return;
  }
  if (cfg.glassUi && glassIsReady()) toPanelOrder(pageA, bg);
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
  // Map travel over the inner portal width (~324 px) so the slide tracks your thumb 1:1 snappily!
  float span = slideUsesGlass(slide.from, slide.to) ? (float)(SLIDE_PORTAL_R * 2) : (float)(slide.axis ? H : W);
  float t = constrain((float)(travel * slide.sign) / span, 0.0f, 1.0f);
  float dt = (now - slide.lastMs) / 1000.0f;
  if (dt > 0.004f) { slide.v = 0.55f * slide.v + 0.45f * (t - slide.t) / dt; slide.lastMs = now; }
  slide.t = t;
}

// Let go: snappy flick commit (>22% drag or gentle flick velocity), otherwise crisp spring back.
static void releaseSlide() {
  slide.settling = true;
  slide.commit = (slide.t > 0.22f && slide.v > -0.6f) || slide.v > 0.72f;
  slide.lastMs = millis();
}

// The panel now shows exactly one of the two pages: make the mirror and the diff cache say so, then
// let the normal redraw continue on top of it.
static void finishSlide() {
  bool glassSlide = slideUsesGlass(slide.from, slide.to);
  slide.on = false;
  if (slide.commit) {
    uint16_t *t = pageA; pageA = pageB; pageB = t;  // the pulled-in page is what the panel shows
    if (shown) memcpy(shown, bg, W * H * 2);         // bg still holds its layer (rendered at the start)
    screen = slide.to;
    shownScreen = screen;
    forceFullFlush = !glassSlide && usesGlassFrame(screen);
    // In Glass mode, pageB is already cleanly rendered on the panel inside the portal and bg holds slide.to:
    // skip the redundant full redraw so settling has ZERO hitch!
    dirty = !glassSlide;
  } else {
    screen = slide.from;  // the mirror and the diff cache never changed
    shownScreen = screen;
    forceFullFlush = false;
    if (glassSlide) {
      renderLayer();  // restore bg in memory without flashing the panel
      dirty = false;
    } else {
      dirty = true;
    }
  }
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
    float step = gap * (1.0f - expf(-dt * 20.0f));  // crisp iOS spring settle
    float minStep = 2.2f * dt;
    if (fabsf(step) < minStep) step = gap > 0 ? minStep : -minStep;
    if (fabsf(step) >= fabsf(gap)) step = gap;
    slide.t += step;
  }
  int spanPx = slideUsesGlass(slide.from, slide.to) ? (SLIDE_PORTAL_R * 2) : (slide.axis ? H : W);
  int px = (int)lroundf(slide.t * (float)spanPx);
  if (px != slide.shownPx) { pushSlideFrame(px); slide.shownPx = px; }
  if (slide.settling && slide.t == (slide.commit ? 1.0f : 0.0f)) finishSlide();
}

static void scrollBy(int d) {
  if (screen == VOICE) { int v = vScroll + d; vScroll = v < 0 ? 0 : v > maxVoiceScroll() ? maxVoiceScroll() : v; }
  else if (screen == THREADS) { int v = thrScroll + d; thrScroll = v < 0 ? 0 : v > maxPickScroll() ? maxPickScroll() : v; }
  else if (screen == MODELS) { int v = mdlScroll + d; mdlScroll = v < 0 ? 0 : v > maxModelScroll() ? maxModelScroll() : v; }
  else if (screen == SETTINGS) setScroll = constrain(setScroll + d, 0, maxSetScroll());
  else if (screen == DETAIL) dScroll = constrain(dScroll + d, 0, maxDetScroll());
  else if (screen == TLIST || screen == PRS) {
    int n;
    portENTER_CRITICAL(&dataMux);
    n = screen == TLIST ? data.nThr : data.nPr;
    portEXIT_CRITICAL(&dataMux);
    int &sc = screen == TLIST ? listScroll : prScroll;
    int rows = screen == TLIST ? (cfg.glassUi ? GLIST_ROWS : CLIST_ROWS) : (cfg.glassUi ? GPR_ROWS : PR_ROWS);
    sc = constrain(sc + d, 0, maxScroll(n, rows));
  }
  dirty = true;
}

static void settingsTap(int x, int y) {
  int sx = cfg.glassUi ? GSET_X : SET_X;
  int sw = cfg.glassUi ? GSET_W : SET_W;
  int sh = cfg.glassUi ? GSET_H : SET_H;
  int sy0 = cfg.glassUi ? GSET_Y0 : SET_Y0;
  int sp = cfg.glassUi ? GSET_PITCH : SET_PITCH;
  int svis = cfg.glassUi ? GSET_VIS : SET_VIS;
  if (x < sx || x > sx + sw) return;
  int visRow = (y - sy0) / sp;
  if (y < sy0 || visRow < 0 || visRow >= svis || (y - sy0) % sp > sh) return;
  int row = setScroll + visRow;
  if (row < 0 || row >= SET_ROWS) return;
  switch (row) {
    case 0:
      cfg.glassUi = !cfg.glassUi;
      saveCfg();
      setScroll = constrain(setScroll, 0, maxSetScroll());
      forceFullFlush = true;
      break;
    case 1:
      threadsReturn = SETTINGS;
      thrScroll = 0;
      screen = THREADS;
      forceFullFlush = true;
      break;
    case 2:
      mdlScroll = 0;
      screen = MODELS;
      forceFullFlush = true;
      break;
    case 3: cfg.voiceAuto = !cfg.voiceAuto; saveCfg(); break;
    case 4: triggerManualSync(); break;
    case 5: cfg.sleep = (cfg.sleep + 1) % N_SLEEP; saveCfg(); break;
    case 6: cfg.bright = (cfg.bright + 1) % 3; saveCfg(); applyBrightness(); break;
    case 7:
      if (cfg.glassUi) {
        screen = BATTERY;
      } else if (petCount > 1) {
        int i = petSelect((cfg.pet + 1) % petCount) ? (cfg.pet + 1) % petCount : 0;
        if (i == 0) petSelect(0);
        cfg.pet = i;
        saveCfg();
      }
      break;
    case 8: startBtSetup(); screen = SETUP; break;
    case 9: bleResetLink(); break;
    case 10: goHome(); return;
  }
  dirty = true;
}

void loop() {
  static uint32_t lastVersion = ~0u, lastDrawMs = 0, lastTouchMs = 0, bootDownMs = 0;
  static bool touchDown = false, bootDown = false;
  static float lastAng = NAN, angAccum = 0;  // circular-swipe scrolling
  static String line;
  uint32_t now = millis();

  // BLE GATT feed from trine (one JSON object or control line per '\n').
  blePoll([](const String &msg) {
    if (msg.length() && msg[0] == '{') applyJson(msg.c_str(), 2);
    else if (msg == "@@PING") bleSendLine("@@PONG");
    else if (msg == "@@WAKE") wake();
    else if (msg == "@@INFO") otaSendInfo();
  });

  // Drain BLE OTA flash writes at high priority; pause touch/animations while flashing.
  static bool prevOtaActive = false;
  bool otaChanged = otaPoll();
  bool otaNow = otaIsActive();
  if (otaNow != prevOtaActive) {
    prevOtaActive = otaNow;
    forceFullFlush = true;
    dirty = true;
    if (otaNow) wake();
  }
  if (otaNow) {
    lastActiveMs = now;
    if (otaChanged) dirty = true;
    if (dirty && (now - lastDrawMs >= 160 || otaGetStatus().phase != OTA_RECEIVING)) {
      dirty = false;
      lastDrawMs = now ? now : 1;
      drawStatic();
    }
    delay(1);
    return;
  }

  static bool prevBleConn = false, prevBleSub = false;
  bool bleConn = bleIsConnected(), bleSub = bleIsSubscribed();
  if (bleConn != prevBleConn || bleSub != prevBleSub) {
    prevBleConn = bleConn;
    prevBleSub = bleSub;
    dirty = true;
  }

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
        else if (a == "setup") { startBtSetup(); screen = SETUP; dirty = true; }
        else if (a == "battery") { if (screen == SETUP) stopBtSetup(); screen = BATTERY; dirty = true; }
        else {
          if (screen == SETUP) stopBtSetup();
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
          int L = cfg.glassUi ? (SLIDE_PORTAL_R * 2) : (slide.axis ? H : W);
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
      else if (line.startsWith("@@BAT")) battMon.printDebug();
      else if (line.startsWith("@@THEME ")) {
        String th = line.substring(8);
        th.trim();
        cfg.glassUi = (th != "pixel");
        saveCfg();
        forceFullFlush = true;
        dirty = true;
        Serial.printf("theme: %s\n", cfg.glassUi ? "Glass" : "Pixel");
      }
      else if (line.startsWith("@@FACE ")) {
        String fm = line.substring(7);
        fm.trim();
        wake();
        screen = HOME;
        glassFaceMode = (fm != "dial");
        if (fm == "auto" || fm == "dial") eyeForceMood = -1;
        else if (fm == "idle") eyeForceMood = EYE_IDLE;
        else if (fm == "happy" || fm == "done") eyeForceMood = EYE_HAPPY;
        else if (fm == "focused" || fm == "running") eyeForceMood = EYE_FOCUSED;
        else if (fm == "waiting") eyeForceMood = EYE_WAITING;
        else if (fm == "sleepy") eyeForceMood = EYE_SLEEPY;
        else if (fm == "error") eyeForceMood = EYE_ERROR;
        dirty = true;
        Serial.printf("face: mode=%d mood=%d\n", (int)glassFaceMode, eyeForceMood);
      }
      else if (line.startsWith("@@BLE")) Serial.printf("ble: name=%s conn=%d sub=%d audio=%d adv=%d mtu=%u rx=%lu tx=%lu peer=%s\n", bleDeviceName(), (int)bleIsConnected(), (int)bleIsSubscribed(), (int)bleIsAudioSubscribed(), (int)bleIsAdvertising(), (unsigned)bleMtu(), (unsigned long)bleRxBytes(), (unsigned long)bleTxBytes(), blePeerName());
      else if (line.startsWith("@@INFO")) Serial.printf("@@INFO {\"fw\":\"%s\",\"hw\":\"%s\",\"ota\":%d,\"mtu\":%u,\"slot\":\"%s\"}\n", TAMA_FW_VERSION, TAMA_HW_VARIANT, otaIsSupported() ? 1 : 0, (unsigned)bleMtu(), otaRunningSlot());
      else if (line.startsWith("@@VCAP ")) {  // dev: "@@VCAP live|committed|partial" or "text|final|" or "sent||"
        String rest = line.substring(7);
        int p1 = rest.indexOf('|');
        int p2 = p1 >= 0 ? rest.indexOf('|', p1 + 1) : -1;
        String st = p1 >= 0 ? rest.substring(0, p1) : rest;
        String cm = (p1 >= 0 && p2 >= 0) ? rest.substring(p1 + 1, p2) : "";
        String ptStr = p2 >= 0 ? rest.substring(p2 + 1) : "";
        wake();
        u8cpy(vText, cm.c_str(), sizeof vText);
        u8cpy(vPartial, ptStr.c_str(), sizeof vPartial);
        screen = VOICE;
        if (st == "live") { vs = V_REC; }
        else if (st == "text") { vs = V_TEXT; vsMs = now; wrapVoiceText(); }
        else if (st == "sent") { vs = V_DONE; vsMs = now; }
        else if (st == "cancel") { voiceCancelDrag = 1.0f; vs = V_TEXT; }
        else { endVoice(); }
        dirty = true;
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
      else if (line.startsWith("@@MEM")) Serial.printf("mem: internal %u (min %u, largest %u), psram %u, naps %lu (%lu by BOOT), ble %d\n", (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM), (unsigned long)napCount, (unsigned long)napGpio, (int)bleIsConnected());
      else if (line.startsWith("@@PERF")) Serial.printf("perf: static %lu us (flush %lu us), pet %lu us, glass %lu us\n", (unsigned long)perfStaticUs, (unsigned long)perfFlushUs, (unsigned long)perfPetUs, (unsigned long)perfGlassUs);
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
  static int startX = 0, startY = 0, lastX = 0, lastY = 0, gMode = 0;  // gMode: 1 circle (outer area), 2 vertical drag
  static float maxMove = 0, yAccum = 0, petAccum = 0;
  static int8_t petDir = 0;
  static bool tapValid = false;
  static uint32_t lastEyeLiveMs = 0;
  bool touching = false;
  if (!lowPower && now - lastTouchMs >= 10) {
    lastTouchMs = now;
    touching = touch.getPoint(tx, ty, 1) > 0;
  } else touching = touchDown;  // between polls keep the previous state
  if (touching && now - lastTouchMs == 0) {
    if (!touchDown) {
      touchDown = true;
      bool wasAwake = (power == AWAKE);
      wake();
      zone = -1;
      startX = tx[0]; startY = ty[0]; lastX = tx[0]; lastY = ty[0]; maxMove = 0; yAccum = 0; petAccum = 0; petDir = 0;
      lastAng = NAN; angAccum = 0; swiped = false;
      { float dx = tx[0] - CX, dy = ty[0] - CY; gMode = (screen == VOICE || screen == THREADS) && dx * dx + dy * dy > 150.0f * 150.0f ? 1 : 2; }
      tapValid = wasAwake;
      preReady = false;
      if (wasAwake && !cfg.glassUi && pageA) { int pd = edgeDirAt(tx[0], ty[0]); if (pd) prerenderSlide(edgeTarget(pd)); }
      if (wasAwake) {
        if (screen == HOME) {
          if (!cfg.glassUi) {
            float dx = tx[0] - CX, dy = ty[0] - CY;
            if (fabsf(dx) < 75 && fabsf(dy) < 125) { zone = 2; playOnce(JUMP); }
            else zone = 0;
          }
        } else if (screen == SETUP) { stopBtSetup(); screen = SETTINGS; dirty = true; }
        else if (screen == BATTERY) { goHome(); }
        else if (screen == VOICE && vs == V_TEXT) {
          if (cfg.voiceAuto) { voiceCtl("CANCEL", vId); endVoice(); }
          else if (cfg.glassUi && !vRun) {
            if (ty[0] >= 306 && ty[0] <= 386 && abs(tx[0] - CX) <= 72) {
              voiceCtl("SEND", vId, "");
              vs = V_SENDING;
              vsMs = now;
              dirty = true;
            }
          } else {
            float dx = tx[0] - CX, dy = ty[0] - CY;
            bool inBand = ty[0] >= BTN_Y - 4 && ty[0] <= BTN_Y + BTN_H + 4 && dx * dx + dy * dy < 215.0f * 215.0f;
            int hit = -1;
            if (inBand && vRun) { for (int b = 0; b < 3; b++) if (tx[0] >= BTN3_X[b] && tx[0] <= BTN3_X[b] + BTN3_W) hit = b; }
            else if (inBand) { if (tx[0] >= BTN_CANCEL_X && tx[0] <= BTN_CANCEL_X + BTN_W) hit = 0; else if (tx[0] >= BTN_SEND_X && tx[0] <= BTN_SEND_X + BTN_W) hit = 1; }
            if (hit == 0) { voiceCtl("CANCEL", vId); endVoice(); }
            else if (hit > 0) { voiceCtl("SEND", vId, !vRun ? "" : hit == 2 ? "steer" : "queue"); vs = V_SENDING; vsMs = now; dirty = true; }
          }
        }
      }
    }
    lastActiveMs = now;
    if (screen == HOME && cfg.glassUi && glassFaceMode && !slide.on) {
      glassLookAt(tx[0], ty[0]);
      // Gentle head-petting detection near upper head (small left-right rubbing -> happy ^ ^ eyes!)
      int stepX = tx[0] - lastX;
      if (ty[0] < 215 && abs(stepX) >= 3 && abs(ty[0] - startY) < 42) {
        int8_t nd = stepX > 0 ? 1 : -1;
        if (petDir != 0 && nd != petDir) petAccum += 1.0f;
        petDir = nd;
        if (petAccum >= 2.0f) {
          triggerEyeHappy(1800);
          petAccum = 0;
          tapValid = false;
        }
      }
      // Live 50-60 FPS eye-only tracking while finger rests/moves on face!
      if (now - lastEyeLiveMs >= 16) {
        lastEyeLiveMs = now;
        static Data ed;
        portENTER_CRITICAL(&dataMux);
        ed = data;
        portEXIT_CRITICAL(&dataMux);
        pushGlassEyesOnly(glassEyeParamsFor(ed, now, false));
      }
    }
    if (zone == 0 && screen == HOME && !cfg.glassUi) lookAt(tx[0], ty[0]);

    float mv = hypotf((float)(tx[0] - startX), (float)(ty[0] - startY));
    if (mv > maxMove) maxMove = mv;
    // Usage bars: horizontal swipe anywhere flips usage pages (never jumps to chats/PRs).
    if (screen == BARS && tapValid && !swiped && !slide.on) {
      int dx = tx[0] - startX, dy = ty[0] - startY;
      if (abs(dx) > 32 && abs(dx) * 2 > abs(dy) * 3) {
        int n;
        portENTER_CRITICAL(&dataMux);
        n = data.n;
        portEXIT_CRITICAL(&dataMux);
        int pages = pageCount(n);
        if (pages > 1) {
          if (dx < 0 && usagePage + 1 < pages) { usagePage++; dirty = true; }
          else if (dx > 0 && usagePage > 0) { usagePage--; dirty = true; }
        }
        swiped = true;
        tapValid = false;
      }
    }
    if (tapValid && !swiped && !slide.on) {
      int dx = tx[0] - startX, dy = ty[0] - startY, dir = 0;
      bool isList = (screen == TLIST || screen == PRS || screen == DETAIL || screen == SETTINGS || screen == THREADS || screen == MODELS);
      if (cfg.glassUi) {
        // High-sensitivity full-screen swipe (works from ANYWHERE on the round watch face!).
        const int GO = 10;
        if (abs(dx) > GO && abs(dx) > (abs(dy) * 5) / 4) {
          dir = dx < 0 ? 2 : 3;
        } else if (!isList && abs(dy) > GO && abs(dy) > (abs(dx) * 5) / 4) {
          dir = dy > 0 ? 1 : 4;
        } else if (isList) {
          // On scrollable lists, allow edge vertical swipe too
          if (startY < 68 && dy > GO && dy > 2 * abs(dx)) dir = 1;
          else if (startY > H - 68 && dy < -GO && -dy > 2 * abs(dx)) dir = 4;
        }
      } else {
        const int EDGE = 90, V_EDGE = isList ? 64 : 90, GO = 14;
        if (startY < V_EDGE && dy > GO && dy > 2 * abs(dx)) dir = 1;
        else if (startX > W - EDGE && dx < -GO && -dx > 2 * abs(dy)) dir = 2;
        else if (startX < EDGE && dx > GO && dx > 2 * abs(dy)) dir = 3;
        else if (startY > H - V_EDGE && dy < -GO && -dy > 2 * abs(dx)) dir = 4;
      }
      if (dir && beginSlide(dir)) { swiped = true; tapValid = false; zone = -1; }
    }
    if (slide.on && !slide.settling) dragSlide(slide.axis ? ty[0] - startY : tx[0] - startX);
    // Glass mode swipe-down-to-cancel preview while reviewing voice captions or recording.
    if (cfg.glassUi && !slide.on && (screen == VOICE || pttHeld) && (vs == V_TEXT || vs == V_REC || vs == V_UP)) {
      int dyDown = ty[0] - startY;
      float nextDrag = dyDown > 26 ? constrain((float)(dyDown - 26) / 96.0f, 0.0f, 1.0f) : 0.0f;
      if (fabsf(nextDrag - voiceCancelDrag) > 0.04f) {
        voiceCancelDrag = nextDrag;
        dirty = true;
      }
    }
    bool scrollable = (!cfg.glassUi && screen == VOICE && vs == V_TEXT && !cfg.voiceAuto) || screen == THREADS || screen == MODELS || screen == TLIST || screen == DETAIL || screen == PRS || screen == SETTINGS;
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
        // Pull-to-refresh at top of chat list, or pull-down at top of detail to load older history.
        if (screen == TLIST && listScroll == 0 && yAccum >= 64.0f && (!manualSyncMs || now - manualSyncMs > 1800)) {
          triggerManualSync();
          yAccum = 0;
          tapValid = false;
        } else if (screen == DETAIL && dScroll == 0 && detShown.more && yAccum >= 64.0f && !detLoadingOlder) {
          loadOlderDetail();
          yAccum = 0;
          tapValid = false;
        }
        const float PX_PER_LINE = (screen == DETAIL || screen == VOICE) ? 20.0f : 36.0f;
        while (yAccum <= -PX_PER_LINE) { scrollBy(1); yAccum += PX_PER_LINE; }
        while (yAccum >= PX_PER_LINE) { scrollBy(-1); yAccum -= PX_PER_LINE; }
      }
    }
    lastX = tx[0];
    lastY = ty[0];
  } else if (!touching) {
    if (touchDown && tapValid && maxMove < 14) {  // a tap (released without moving)
      if (screen == SETTINGS) settingsTap(startX, startY);
      else if (screen == THREADS) pickTap(startX, startY);
      else if (screen == MODELS) modelTap(startX, startY);
      else if (screen == TLIST) chatListTap(startX, startY);
      else if (screen == DETAIL) detailTap(startX, startY);
      else if (screen == HOME && cfg.glassUi && startY >= 292 && startY <= 354 && abs(startX - CX) < 115) {
        if (glassFaceMode) { glassFaceMode = false; dirty = true; }  // tap bottom pill on face -> Usage Dial / Pair
        else { screen = BATTERY; dirty = true; }  // tap meta line on dial -> Battery screen
      }
      else if (screen == HOME && cfg.glassUi && glassFaceMode && abs(startX - CX) < 130 && startY >= 145 && startY <= 290) {
        // Playful character interaction on tap: left/right eye wink, center smile -> happy bounce!
        if (startX < CX - 18) triggerEyeWink(-1);
        else if (startX > CX + 18) triggerEyeWink(1);
        else triggerEyeHappy(1400);
        static Data td;
        portENTER_CRITICAL(&dataMux);
        td = data;
        portEXIT_CRITICAL(&dataMux);
        pushGlassEyesOnly(glassEyeParamsFor(td, now, false));
      }
      else if (screen == HOME && ((cfg.glassUi && !glassFaceMode && abs(startX - CX) < 130 && startY >= 140 && startY <= 290) || (!cfg.glassUi && startY >= 356 && startY <= 434 && abs(startX - CX) < 150))) {
        if (cfg.glassUi && !glassFaceMode) {
          int n;
          portENTER_CRITICAL(&dataMux);
          n = data.n;
          portEXIT_CRITICAL(&dataMux);
          if (n <= 1) glassFaceMode = true;
          else { sel++; if ((sel % n) == 0) glassFaceMode = true; }
        } else {
          sel++;
        }
        dirty = true;
      }
      else if (screen == VOICE && vs == V_TEXT && !cfg.voiceAuto && startY >= 56 && startY <= 90 && startX >= V_TEXT_X && startX <= V_TEXT_X + V_TEXT_W) {
        threadsReturn = VOICE; thrScroll = 0; screen = THREADS; forceFullFlush = true; dirty = true;  // tap the title: change the chat
      }
    }
    if (slide.on && !slide.settling) releaseSlide();
    if (voiceCancelDrag > 0.0f) {
      bool doCancel = voiceCancelDrag >= 0.65f;
      voiceCancelDrag = 0.0f;
      if (doCancel) {
        if (pttHeld) { pttHeld = false; micStop(); finishBleVoiceStream(true); endVoice(); }
        else if (vs == V_TEXT || vs == V_UP) { voiceCtl("CANCEL", vId); endVoice(); }
      } else {
        dirty = true;
      }
    }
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
  if (boot && bootDown && !pttHeld && vs == V_NONE && now - bootDownMs > 450) {
    wake();
    if (micStart()) {
      pttHeld = true;
      vs = V_REC;
      vText[0] = 0;
      vPartial[0] = 0;
      voiceCancelDrag = 0.0f;
      portENTER_CRITICAL(&dataMux);
      vBaseId = data.vid;
      portEXIT_CRITICAL(&dataMux);
      if (screen == DETAIL) { strlcpy(voiceTo, detId, sizeof voiceTo); voiceReturn = DETAIL; }
      else { voiceTo[0] = 0; voiceReturn = HOME; screen = HOME; }
      startBleVoiceStream();
      dirty = true;
    }
  }
  if (pttHeld && bleVoiceActive) {
    pumpBleVoiceAudio(false);
  }
  if (!boot && bootDown) {
    bootDown = false;
    if (pttHeld) {
      pttHeld = false;
      micStop();
      int peak = 0;
      { const int16_t *d = micData(); size_t n = micSamples(); for (size_t i = 0; i < n; i += 4) { int v = abs(d[i]); if (v > peak) peak = v; } }
      if (micSamples() < MIC_RATE * 4 / 10) { finishBleVoiceStream(true); vs = V_NONE; vText[0] = 0; vPartial[0] = 0; }  // under 0.4 s: ignore
      else if (peak < 24 && !hasLiveCaptionText()) { finishBleVoiceStream(true); strlcpy(vErr, "mic is silent", sizeof vErr); vs = V_ERR; vsMs = now; screen = VOICE; }
      else {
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
        if (screen == THREADS) { screen = threadsReturn; forceFullFlush = true; dirty = true; }
        else if (screen == MODELS) { screen = SETTINGS; forceFullFlush = true; dirty = true; }
        else if (screen == DETAIL) { screen = TLIST; forceFullFlush = true; }
        else if (screen == HOME) { screen = BARS; usagePage = 0; }
        else if (screen == BARS && usagePage + 1 < pages) usagePage++;
        else { if (screen == SETUP) stopBtSetup(); screen = HOME; }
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
        if (screen == SETTINGS || screen == SETUP) { if (screen == SETUP) stopBtSetup(); goHome(); }
        else { setScroll = 0; screen = SETTINGS; dirty = true; }
        pwrWokeMs = now;
      } else if (e.shortPress) {
        wake();
        if (screen == SETTINGS || screen == SETUP) { if (screen == SETUP) stopBtSetup(); goHome(); }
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

  // Stabilized battery / USB power (OCV LUT + load compensation + median/EMA + monotonic filter).
  static uint32_t lastBatMs = 0;
  if (pmuOk && (lastBatMs == 0 || now - lastBatMs > 1000)) {
    lastBatMs = now ? now : 1;
    bool prevV = vbusIn, prevC = batCharging;
    uint8_t dispLoad = power == SLEEP ? 0 : power == DIMMED ? 1 : (uint8_t)(cfg.bright + 1);
    battMon.update(now, dispLoad, bleIsConnected() || bleIsAdvertising());
    const BatteryStatus &bs = battMon.status();
    batPresent = bs.present;
    batPct = bs.percent;
    batCharging = bs.charging;
    vbusIn = bs.vbusIn;
    static bool first = true;
    if (!first && ((vbusIn && !prevV) || (batCharging && !prevC))) { chargeAnimMs = now ? now : 1; wake(); playOnce(JUMP); }
    first = false;
  }
  uint32_t key = (batPresent << 0) | (batCharging << 1) | (vbusIn << 2) | (linkFresh() << 3) | ((uint32_t)dataSrc << 4) | ((uint32_t)bleIsConnected() << 6) | ((uint32_t)(batPct & 0x7F) << 8);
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

  // Voice session progress (driven by live partial captions & final status from GlassCode / USB bridge).
  if (vs == V_REC || pttHeld) {
    lastActiveMs = now;  // never dim or sleep while recording
    // Pull live streaming captions ("st": "live") while speaking!
    portENTER_CRITICAL(&dataMux);
    if (data.vid > vBaseId && !strcmp(data.vst, "live")) {
      if (strcmp(vText, data.vtext) || strcmp(vPartial, data.vpartial)) {
        strlcpy(vText, data.vtext, sizeof vText);
        strlcpy(vPartial, data.vpartial, sizeof vPartial);
        strlcpy(vTo, data.vto, sizeof vTo);
        vRun = data.vrun;
        vId = data.vid;
        dirty = true;
      }
    }
    portEXIT_CRITICAL(&dataMux);
  }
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
      if (!strcmp(dst, "live") && vs == V_UP) {
        if (strcmp(vText, data.vtext) || strcmp(vPartial, data.vpartial)) {
          strlcpy(vText, data.vtext, sizeof vText);
          strlcpy(vPartial, data.vpartial, sizeof vPartial);
          strlcpy(vTo, data.vto, sizeof vTo);
          vRun = data.vrun;
          vId = dvid;
          dirty = true;
        }
      } else if (!strcmp(dst, "text") && vs != V_TEXT) {
        strlcpy(vText, data.vtext, sizeof vText);
        vPartial[0] = 0;
        strlcpy(vTo, data.vto, sizeof vTo);
        vRun = data.vrun;
        vId = dvid;
        vs = V_TEXT;
        vsMs = now;
        needWrap = true;
      }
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
      Serial.printf("nap: %lu naps, %lu by BOOT, ble %d\n", (unsigned long)napCount, (unsigned long)napGpio, (int)bleIsConnected());
    } else if ((!vbusIn || napDev) && vs == V_NONE && !bootDown && !pttHeld) {
      enterLowPower();
      // Keep radio alive while connected to GlassCode so agent alerts wake the display;
      // light-sleep only when disconnected to maximize battery life.
      if (!bleIsConnected() && !bleIsAdvertising()) { nap(); return; }
    }
    delay(40);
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
  if (manualSyncMs && now - manualSyncMs >= 2000) { manualSyncMs = 0; dirty = true; }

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
  } else if (usesGlassFrame(screen) && power == AWAKE && !touchDown) {
    // Smooth Liquid Glass animation while never starving touch or swipe gestures!
    static uint32_t lastGlassMs = 0;
    uint32_t cadence = (pttHeld || screen == VOICE || screen == SETUP || (screen == HOME && glassFaceMode)) ? 16 : 30;
    if (now - lastGlassMs >= cadence) {
      lastGlassMs = now;
      static Data gd;
      portENTER_CRITICAL(&dataMux);
      gd = data;
      portEXIT_CRITICAL(&dataMux);
      GlassFrameParams gp = glassParamsFor(gd, now);
      if (gp.waveAmp > 0.015f) {
        pushGlassFull(bg, gp);
      } else {
        // Pure-rim screens keep all UI strictly inside r <= 160: pass nullptr to skip all PSRAM srcRow reads!
        bool showEyes = (screen == HOME && glassFaceMode && !pttHeld && !(chargeAnimMs && now - chargeAnimMs < CHARGE_ANIM_MS));
        bool pureRim = (screen == HOME && !pttHeld) || screen == SETUP || screen == BATTERY ||
                       screen == SETTINGS || screen == BARS || screen == TLIST || screen == PRS ||
                       (screen == VOICE && vs == V_DONE);
        GlassEyeParams ep = showEyes ? glassEyeParamsFor(gd, now, power == DIMMED) : GlassEyeParams{};
        pushGlassRimAndEyes(pureRim ? nullptr : bg, gp, showEyes, ep);
      }
    }
  }
  if (serialUploadPending) {  // the "LISTENING..." frame is already on screen
    serialUploadPending = false;
    uploadSerialInline();
  }
  if (power == AWAKE && !cfg.glassUi) stepAnimation(now, act);  // dimmed or Glass mode: pet stays off
  delay(cfg.glassUi ? 1 : 5);
}
