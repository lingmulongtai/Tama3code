#pragma once
#include <stdint.h>
#include <stddef.h>

#include "glass_fonts.h"

// Liquid Glass 466x466 round AMOLED software renderer.
// Pure C++ (no Arduino dependencies) so the exact same renderer compiles on ESP32-S3
// and in the macOS host simulator (tools/glass_sim.cpp).

static constexpr int GLASS_W = 466;
static constexpr int GLASS_H = 466;
static constexpr int GLASS_CX = GLASS_W / 2;
static constexpr int GLASS_CY = GLASS_H / 2;
static constexpr int GLASS_R = 233;

enum GlassMood : uint8_t {
  GLASS_IDLE = 0,     // crisp crystal rim: ice-white + cool blue + subtle warm prism
  GLASS_ACTIVE = 1,   // electric blue-cyan aurora pulse (agent running / voice listening)
  GLASS_WAITING = 2,  // warm amber-gold breathing rim (approval needed)
  GLASS_DONE = 3,     // vibrant emerald-teal dual glow (task done / sent / connected)
  GLASS_PAIRING = 4,  // deep sapphire-blue layered glow (BLE pairing)
  GLASS_ERROR = 5,    // coral-crimson pulse (error / offline)
};

struct GlassFrameParams {
  GlassMood mood = GLASS_IDLE;
  float timeSec = 0.0f;       // continuous animation clock
  float gaugeFrac = -1.0f;    // <0 = full ring; 0..1 = usage arc from 12 o'clock clockwise
  float waveAmp = 0.0f;       // 0..1 central aurora waveform intensity
  float pulse = 0.0f;         // 0..1 extra glow boost (e.g., mic peak or transition energy)
  uint8_t refractStrength = 255;  // 0..255 edge lens refraction intensity
};

// Allocate and precompute the radial glass lens LUT (~540 KB in PSRAM on ESP32-S3).
// Must be called once at boot before rendering.
bool glassInit();
bool glassIsReady();

// Pack 8-bit RGB into little-endian RGB565 (canvas format).
static inline uint16_t glassRgb565(uint8_t r, uint8_t g, uint8_t b) {
  return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

// Clear 466x466 RGB565 framebuffer to pure AMOLED black.
void glassClear(uint16_t *fb);

// Antialiased 4-bit font measurement and rendering (little-endian RGB565 canvas).
int glassMeasureText(const GlassFont &font, const char *s);
// align: 0 = left, 1 = center, 2 = right. y = baseline position.
void glassDrawText(uint16_t *fb, const GlassFont &font, const char *s, int x, int y,
                   uint16_t color, uint8_t align = 0, uint8_t alpha = 255);
// Draw text centered vertically inside [cy - lineH/2, cy + lineH/2].
void glassDrawTextCentered(uint16_t *fb, const GlassFont &font, const char *s, int cx, int cy,
                           uint16_t color, uint8_t alpha = 255);

// Antialiased SDF vector icons and surfaces.
void glassDrawPill(uint16_t *fb, int x, int y, int w, int h, int radius,
                   uint16_t fill, uint16_t border, uint8_t borderAlpha = 180);
void glassDrawProgressPill(uint16_t *fb, int x, int y, int w, int h, float frac,
                           uint16_t trackColor, uint16_t fillLeft, uint16_t fillRight);
void glassDrawDot(uint16_t *fb, float cx, float cy, float r, uint16_t color, uint8_t alpha = 255);
void glassDrawIconBluetooth(uint16_t *fb, int cx, int cy, float size, uint16_t color);
void glassDrawIconBattery(uint16_t *fb, int cx, int cy, float scale, int pct, bool charging,
                          uint16_t shellColor, uint16_t fillColor);
void glassDrawIconMic(uint16_t *fb, int cx, int cy, float scale, uint16_t color);
void glassDrawIconCheck(uint16_t *fb, int cx, int cy, float size, uint16_t color);

// Prepare per-frame 256-angle prism lighting LUT (<0.03 ms). Call once per frame before bands.
void glassBeginFrame(const GlassFrameParams &params);

// Query the circular glass span [glassX0, glassX1) and inner flat span [flatX0, flatX1) for row y.
// Enables fast partial-update DMA of only the outer glass bezel during idle animations (~60 FPS).
void glassRowSpans(int y, int &glassX0, int &flatX0, int &flatX1, int &glassX1);

// Render one horizontal band [y0, y0 + h) for [x0, x0 + w) into `outBe` (big-endian RGB565
// ready for CO5300 QSPI DMA). Applies edge glass refraction, chromatic aberration, central
// aurora waveform (if waveAmp > 0), and multi-layer prism Fresnel rim.
void glassRenderBand(int y0, int h, int x0, int w, const uint16_t *srcLe, uint16_t *outBe);

// Same as glassRenderBand, while sliding between two LE RGB565 pages `srcA` and `srcB`
// (axis: 0=horizontal, 1=vertical; sign: +1 or -1; px: slide offset in pixels).
// Both pages pass through the physical glass edge lens and refract seamlessly!
void glassRenderSlideBand(int y0, int h, int x0, int w, const uint16_t *srcA, const uint16_t *srcB,
                          uint8_t axis, int8_t sign, int px, uint16_t *outBe);
