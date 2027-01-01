// Host simulator for the Tama3code Liquid Glass renderer (macOS/Linux).
// Renders the exact ESP32-S3 C++ renderer (firmware/src/glass_fx.cpp) to 466x466 PPM frames
// and reports per-frame render time so we can inspect visual craft before flashing hardware.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "../firmware/src/glass_fx.h"

static void writePpm(const std::string &path, const uint16_t *beFb) {
  FILE *f = fopen(path.c_str(), "wb");
  if (!f) {
    perror(path.c_str());
    return;
  }
  fprintf(f, "P6\n%d %d\n255\n", GLASS_W, GLASS_H);
  std::vector<uint8_t> rgb((size_t)GLASS_W * GLASS_H * 3);
  for (int i = 0; i < GLASS_W * GLASS_H; i++) {
    uint16_t be = beFb[i];
    uint16_t le = (uint16_t)((be >> 8) | (be << 8));
    uint8_t r = (uint8_t)((le >> 8) & 0xF8);
    uint8_t g = (uint8_t)((le >> 3) & 0xFC);
    uint8_t b = (uint8_t)((le << 3) & 0xF8);
    rgb[i * 3 + 0] = r | (r >> 5);
    rgb[i * 3 + 1] = g | (g >> 6);
    rgb[i * 3 + 2] = b | (b >> 5);
  }
  fwrite(rgb.data(), 1, rgb.size(), f);
  fclose(f);
}

static void renderFull(const uint16_t *src, uint16_t *outBe, const GlassFrameParams &p) {
  glassBeginFrame(p);
  for (int y = 0; y < GLASS_H; y += 8) {
    int h = y + 8 <= GLASS_H ? 8 : GLASS_H - y;
    glassRenderBand(y, h, 0, GLASS_W, src, outBe + y * GLASS_W);
  }
}

int main(int argc, char **argv) {
  std::string outDir = argc > 1 ? argv[1] : ".";
  if (!glassInit()) {
    fprintf(stderr, "glassInit failed\n");
    return 1;
  }

  std::vector<uint16_t> srcA((size_t)GLASS_W * GLASS_H, 0);
  std::vector<uint16_t> srcB((size_t)GLASS_W * GLASS_H, 0);
  std::vector<uint16_t> outBe((size_t)GLASS_W * GLASS_H, 0);

  const uint16_t WHITE = glassRgb565(245, 248, 255);
  const uint16_t DIM = glassRgb565(138, 150, 172);
  const uint16_t MINT = glassRgb565(72, 238, 185);
  const uint16_t BLUE = glassRgb565(92, 168, 255);

  // 1) Home (Usage limit gauge + minimal typography)
  glassClear(srcA.data());
  glassDrawText(srcA.data(), GLASS_FONT_BODY, "Codex · 5h", GLASS_CX, 154, DIM, 1);
  glassDrawTextCentered(srcA.data(), GLASS_FONT_HERO, "78%", GLASS_CX, GLASS_CY - 4, WHITE);
  glassDrawText(srcA.data(), GLASS_FONT_BODY, "Resets in 2h 14m", GLASS_CX, 304, DIM, 1);
  const char *meta = "BLE · 82%";
  int metaW = glassMeasureText(GLASS_FONT_SMALL, meta);
  glassDrawDot(srcA.data(), (float)(GLASS_CX - metaW / 2 - 10), 344.0f, 3.8f, MINT);
  glassDrawText(srcA.data(), GLASS_FONT_SMALL, meta, GLASS_CX + 6, 349, DIM, 1);
  for (int i = 0; i < 4; i++) {
    glassDrawDot(srcA.data(), GLASS_CX - 18 + i * 12, 384, 3.0f, i == 0 ? WHITE : glassRgb565(64, 72, 88));
  }
  auto t0 = std::chrono::high_resolution_clock::now();
  GlassFrameParams homeP{GLASS_IDLE, 1.4f, 0.78f, 0.0f, 0.0f, 255};
  renderFull(srcA.data(), outBe.data(), homeP);
  auto t1 = std::chrono::high_resolution_clock::now();
  printf("home render: %.2f ms\n", std::chrono::duration<double, std::milli>(t1 - t0).count());
  writePpm(outDir + "/sim_home.ppm", outBe.data());

  // 2) Voice / Active Aurora Waveform
  glassClear(srcB.data());
  GlassFrameParams waveP{GLASS_ACTIVE, 2.1f, -1.0f, 0.95f, 0.6f, 255};
  renderFull(srcB.data(), outBe.data(), waveP);
  writePpm(outDir + "/sim_wave.ppm", outBe.data());

  // 3) Bluetooth Ready to pair
  glassClear(srcB.data());
  glassDrawIconBluetooth(srcB.data(), GLASS_CX, 166, 46.0f, WHITE);
  glassDrawTextCentered(srcB.data(), GLASS_FONT_TITLE, "Ready to", GLASS_CX, 232, WHITE);
  glassDrawTextCentered(srcB.data(), GLASS_FONT_TITLE, "pair", GLASS_CX, 272, WHITE);
  glassDrawText(srcB.data(), GLASS_FONT_SMALL, "Tama3code-A1B2", GLASS_CX, 332, BLUE, 1);
  GlassFrameParams pairP{GLASS_PAIRING, 1.8f, -1.0f, 0.0f, 0.3f, 255};
  renderFull(srcB.data(), outBe.data(), pairP);
  writePpm(outDir + "/sim_pair.ppm", outBe.data());

  // 4) Done / Checkmark
  glassClear(srcB.data());
  glassDrawIconCheck(srcB.data(), GLASS_CX, GLASS_CY, 54.0f, MINT);
  GlassFrameParams doneP{GLASS_DONE, 0.8f, -1.0f, 0.0f, 0.4f, 255};
  renderFull(srcB.data(), outBe.data(), doneP);
  writePpm(outDir + "/sim_done.ppm", outBe.data());

  // 5) Battery Screen (82%)
  glassClear(srcB.data());
  glassDrawIconBattery(srcB.data(), GLASS_CX, 178, 1.25f, 82, false, glassRgb565(185, 198, 220), WHITE);
  glassDrawTextCentered(srcB.data(), GLASS_FONT_HERO, "82%", GLASS_CX, 252, WHITE);
  glassDrawText(srcB.data(), GLASS_FONT_SMALL, "On battery", GLASS_CX, 316, DIM, 1);
  GlassFrameParams batP{GLASS_IDLE, 3.2f, -1.0f, 0.0f, 0.0f, 255};
  renderFull(srcB.data(), outBe.data(), batP);
  writePpm(outDir + "/sim_battery.ppm", outBe.data());

  // 6) Mid-swipe transition (Home -> Battery) showing live edge lens refraction & chromatic aberration!
  GlassFrameParams slideP{GLASS_IDLE, 2.0f, -1.0f, 0.0f, 0.2f, 255};
  glassBeginFrame(slideP);
  for (int y = 0; y < GLASS_H; y += 8) {
    int h = y + 8 <= GLASS_H ? 8 : GLASS_H - y;
    glassRenderSlideBand(y, h, 0, GLASS_W, srcA.data(), srcB.data(), 0, -1, 185, outBe.data() + y * GLASS_W);
  }
  writePpm(outDir + "/sim_slide.ppm", outBe.data());

  return 0;
}
