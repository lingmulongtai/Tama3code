// Host simulator for the Tama3code Liquid Glass renderer (macOS/Linux).
// Renders key scenes matching the 4K reference frames so we can inspect side-by-side fidelity.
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

  std::vector<uint16_t> src((size_t)GLASS_W * GLASS_H, 0);
  std::vector<uint16_t> outBe((size_t)GLASS_W * GLASS_H, 0);

  const uint16_t WHITE = glassRgb565(246, 249, 255);
  const uint16_t DIM = glassRgb565(138, 150, 172);
  const uint16_t MINT = glassRgb565(56, 240, 184);
  const uint16_t BLUE = glassRgb565(42, 136, 255);
  const uint16_t RED = glassRgb565(255, 76, 62);

  // 1) Central liquid-glass plasma waveform (Ref 00:02)
  glassClear(src.data());
  auto t0 = std::chrono::high_resolution_clock::now();
  renderFull(src.data(), outBe.data(), {GLASS_ACTIVE, 1.85f, -1.0f, 0.92f, 0.85f, 255});
  auto t1 = std::chrono::high_resolution_clock::now();
  printf("wave render: %.2f ms\n", std::chrono::duration<double, std::milli>(t1 - t0).count());
  writePpm(outDir + "/sim_wave.ppm", outBe.data());

  // 2) Live Captions — Multi-line energetic braided caustic ring (Ref 00:05.2)
  glassClear(src.data());
  glassDrawLiveCaptions(src.data(), "Let's move the review to Thursday, and bring the", "new prototype.", GLASS_CY, 255);
  renderFull(src.data(), outBe.data(), {GLASS_CAPTIONS, 2.35f, -1.0f, 0.0f, 0.95f, 255});
  writePpm(outDir + "/sim_captions.ppm", outBe.data());

  // 3) Done — Hollow emerald neon checkmark + dual organic emerald ring (Ref 00:09.1)
  glassClear(src.data());
  glassDrawIconCheck(src.data(), GLASS_CX, GLASS_CY, 50.0f, MINT);
  renderFull(src.data(), outBe.data(), {GLASS_DONE, 0.9f, -1.0f, 0.0f, 0.3f, 255});
  writePpm(outDir + "/sim_done.ppm", outBe.data());

  // 4) Bluetooth — Sapphire icon + Ready to pair + asymmetric blue crescents (Ref 00:13.5)
  glassClear(src.data());
  glassDrawIconBluetooth(src.data(), GLASS_CX, 152, 54.0f, BLUE);
  glassDrawTextCentered(src.data(), GLASS_FONT_TITLE, "Ready to", GLASS_CX, 224, WHITE);
  glassDrawTextCentered(src.data(), GLASS_FONT_TITLE, "pair", GLASS_CX, 272, WHITE);
  renderFull(src.data(), outBe.data(), {GLASS_PAIRING, 1.55f, -1.0f, 0.0f, 0.2f, 255});
  writePpm(outDir + "/sim_pair.ppm", outBe.data());

  // 5) Battery — Compact icon + 82% + asymmetric crystal crescents (Ref 00:18.2)
  glassClear(src.data());
  glassDrawIconBattery(src.data(), GLASS_CX, 188, 1.12f, 82, false, glassRgb565(225, 232, 245), WHITE);
  glassDrawTextCentered(src.data(), GLASS_FONT_STAT, "82%", GLASS_CX, 248, WHITE);
  renderFull(src.data(), outBe.data(), {GLASS_IDLE, 2.7f, -1.0f, 0.0f, 0.0f, 255});
  writePpm(outDir + "/sim_battery.ppm", outBe.data());

  // 6) Cancel Voice — Fiery crimson-orange caustic bottom sweep + red X (Ref quote 00:14)
  glassClear(src.data());
  glassDrawLiveCaptions(src.data(), "Actually, make it Friday morning", nullptr, GLASS_CY - 14, 92);
  glassDrawIconCancelX(src.data(), GLASS_CX, 326, 36.0f, RED);
  renderFull(src.data(), outBe.data(), {GLASS_CANCEL, 1.4f, -1.0f, 0.0f, 0.9f, 255});
  writePpm(outDir + "/sim_cancel.ppm", outBe.data());

  // 7) Ready-to-Send Voice Caption — Calm crystal ring + send arrow (Ref quote 00:18)
  glassClear(src.data());
  glassDrawLiveCaptions(src.data(), "Actually, make it Friday morning", nullptr, GLASS_CY - 18, 255);
  glassDrawIconSendArrow(src.data(), GLASS_CX, 336, 34.0f, WHITE);
  renderFull(src.data(), outBe.data(), {GLASS_IDLE, 0.85f, -1.0f, 0.0f, 0.0f, 255});
  writePpm(outDir + "/sim_send.ppm", outBe.data());

  // 8) Home Usage Limit (Tama3code main view)
  glassClear(src.data());
  glassDrawText(src.data(), GLASS_FONT_BODY, "Codex · 5h", GLASS_CX, 164, DIM, 1);
  glassDrawTextCentered(src.data(), GLASS_FONT_HERO, "78%", GLASS_CX, GLASS_CY - 4, WHITE);
  glassDrawText(src.data(), GLASS_FONT_SMALL, "Resets in 2h 14m", GLASS_CX, 294, DIM, 1);
  const char *meta = "BLE · 82%";
  int mw = glassMeasureText(GLASS_FONT_SMALL, meta);
  glassDrawDot(src.data(), (float)(GLASS_CX - mw / 2 - 10), 332.0f, 3.6f, MINT);
  glassDrawText(src.data(), GLASS_FONT_SMALL, meta, GLASS_CX + 6, 337, DIM, 1);
  renderFull(src.data(), outBe.data(), {GLASS_IDLE, 1.2f, 0.78f, 0.0f, 0.0f, 255});
  writePpm(outDir + "/sim_home.ppm", outBe.data());

  // 9) Live caption progression animation strip (4 stages: speaking -> growing -> final -> sent)
  const char *stagesC[4] = {
      "Let's move",
      "Let's move the review to",
      "Let's move the review to Thursday, and bring the",
      "Let's move the review to Thursday, and bring the new prototype.",
  };
  const char *stagesP[4] = {
      "the review",
      "Thursday,",
      "new prototype.",
      nullptr,
  };
  const float stageT[4] = {0.4f, 1.3f, 2.35f, 3.2f};
  for (int i = 0; i < 4; i++) {
    glassClear(src.data());
    glassDrawLiveCaptions(src.data(), stagesC[i], stagesP[i], i == 3 ? GLASS_CY - 18 : GLASS_CY, 255);
    if (i == 3) glassDrawIconSendArrow(src.data(), GLASS_CX, 356, 32.0f, WHITE);
    renderFull(src.data(), outBe.data(), {i == 3 ? GLASS_IDLE : GLASS_CAPTIONS, stageT[i], -1.0f, 0.0f, 0.92f, 255});
    writePpm(outDir + "/sim_stage_" + std::to_string(i) + ".ppm", outBe.data());
  }

  // 10) Liquid Glass Companion Eyes (@ahm3dhub inspired: Idle / Look Right / Happy / Waiting / Sleepy)
  struct EyeDemo { const char *tag; GlassMood rm; GlassEyeParams ep; const char *top; const char *pill; };
  const EyeDemo eyeDemos[4] = {
      {"eye_idle", GLASS_IDLE, {EYE_IDLE, 0.0f, 0.0f, 0.0f, 0.0f}, "CODEX", "78%"},
      {"eye_look", GLASS_IDLE, {EYE_IDLE, 0.72f, 0.0f, 0.0f, 0.0f}, "CODEX", "78%"},
      {"eye_happy", GLASS_DONE, {EYE_HAPPY, 0.0f, 0.0f, 0.0f, 0.0f}, "DONE", "78%"},
      {"eye_sleepy", GLASS_WAITING, {EYE_SLEEPY, 0.0f, 0.1f, 0.0f, 0.0f}, "WAITING", "48%"},
  };
  for (int i = 0; i < 4; i++) {
    glassClear(src.data());
    glassDrawText(src.data(), GLASS_FONT_SMALL, eyeDemos[i].top, GLASS_CX, 118, glassRgb565(98, 112, 136), 1);
    glassDrawCompanionEyes(src.data(), eyeDemos[i].ep);
    glassDrawPill(src.data(), GLASS_CX - 48, 304, 96, 30, 15, glassRgb565(18, 22, 32), glassRgb565(56, 68, 92), 140);
    glassDrawTextCentered(src.data(), GLASS_FONT_SMALL, eyeDemos[i].pill, GLASS_CX, 319, WHITE);
    renderFull(src.data(), outBe.data(), {eyeDemos[i].rm, 1.4f + i * 0.6f, -1.0f, 0.0f, 0.25f, 0});
    writePpm(outDir + "/sim_" + eyeDemos[i].tag + ".ppm", outBe.data());
  }

  return 0;
}
