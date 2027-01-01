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
  GLASS_IDLE = 0,       // asymmetric crystal crescents: white core + ice-blue + warm amber edge
  GLASS_ACTIVE = 1,     // voice listening: bright blue/amber chromatic ribbon + central plasma wave
  GLASS_CAPTIONS = 2,   // live voice captions: energetic braiding multi-ribbon caustic prism ring
  GLASS_WAITING = 3,    // approval needed: warm amber-gold breathing crystal arcs
  GLASS_DONE = 4,       // emerald-cyan dual organic glass ring (sent / done / connected)
  GLASS_PAIRING = 5,    // deep sapphire-blue asymmetric layered crescents (BLE Ready to pair)
  GLASS_CANCEL = 6,     // fiery crimson-orange caustic glass (cancelling voice)
  GLASS_ERROR = 7,      // coral-crimson pulse (error / offline)
};

struct GlassFrameParams {
  GlassMood mood = GLASS_IDLE;
  float timeSec = 0.0f;           // continuous animation clock
  float gaugeFrac = -1.0f;        // <0 = full/organic ring; 0..1 = usage arc from 12 o'clock CW
  float waveAmp = 0.0f;           // 0..1 central liquid-glass plasma ribbon wave
  float voiceEnergy = 0.0f;       // 0..1 drives outer caustic ribbon undulation & braiding
  uint8_t refractStrength = 0;    // 0 = direct sharp interior; >0 = convex edge RGB refraction
};

// Allocate and precompute radial polar + edge-refraction LUT in PSRAM (~1 MB).
bool glassInit();
bool glassIsReady();

// Pack 8-bit RGB into little-endian RGB565 (canvas format).
static inline uint16_t glassRgb565(uint8_t r, uint8_t g, uint8_t b) {
  return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

// Clear 466x466 RGB565 framebuffer to pure AMOLED black.
void glassClear(uint16_t *fb);

// Antialiased 4-bit font measurement and rendering (LE RGB565 canvas).
int glassMeasureText(const GlassFont &font, const char *s);
// align: 0 = left, 1 = center, 2 = right. y = baseline position.
void glassDrawText(uint16_t *fb, const GlassFont &font, const char *s, int x, int y,
                   uint16_t color, uint8_t align = 0, uint8_t alpha = 255);
void glassDrawTextCentered(uint16_t *fb, const GlassFont &font, const char *s, int cx, int cy,
                           uint16_t color, uint8_t alpha = 255);

// Word-wrapped centered live caption block (dynamic font sizing + soft fade on trailing partial).
// Automatically chooses GLASS_FONT_TITLE for short captions (1-2 lines) and GLASS_FONT_CAPTION
// for longer captions (3-5 lines), centered vertically in the circular glass.
void glassDrawLiveCaptions(uint16_t *fb, const char *committed, const char *partial,
                           int cy = GLASS_CY, uint8_t textAlpha = 255);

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
// Hollow neon-outline checkmark matching the reference AMOLED completion screen.
void glassDrawIconCheck(uint16_t *fb, int cx, int cy, float size, uint16_t color);
// Upward send arrow and cancel cross for voice confirmation / cancellation.
void glassDrawIconSendArrow(uint16_t *fb, int cx, int cy, float size, uint16_t color);
void glassDrawIconCancelX(uint16_t *fb, int cx, int cy, float size, uint16_t color);

// Expressive Liquid Glass glowing companion eyes (inspired by @ahm3dhub round AMOLED dial).
enum GlassEyeMood : uint8_t {
  EYE_IDLE = 0,     // luminous sapphire-white glowing pill eyes + tiny smile
  EYE_HAPPY = 1,    // emerald glowing upward smile arcs (^ ^) for done / sent
  EYE_FOCUSED = 2,  // slightly narrowed active eyes glancing while agent works
  EYE_WAITING = 3,  // wide attentive eyes with warm golden tint (approval needed)
  EYE_SLEEPY = 4,   // calm half-closed horizontal pill eyes before dimming
  EYE_ERROR = 5,    // soft coral worried eyes
};

struct GlassEyeParams {
  GlassEyeMood mood = EYE_IDLE;
  float lookX = 0.0f;    // -1..+1 horizontal gaze offset
  float lookY = 0.0f;    // -1..+1 vertical gaze offset
  float blink = 0.0f;    // 0 = open, 1 = fully closed blink
  float bobY = 0.0f;     // gentle vertical breathing / bounce offset in px
  int8_t winkSide = 0;   // -1 = left eye wink, +1 = right eye wink, 0 = none
};

static constexpr int EYE_BOX_X = 132;
static constexpr int EYE_BOX_Y = 148;
static constexpr int EYE_BOX_W = 202;  // even width for CO5300 QSPI window
static constexpr int EYE_BOX_H = 140;  // even height

// Inner circular slide portal radius: sliding pages stay strictly inside the glowing outer ring
// with a smooth radial fade to pure AMOLED black (zero text/ring overlap, ~50-60 FPS slides!).
static constexpr int SLIDE_PORTAL_R = 162;

// Query inner slide portal span [x0, x1) for row y (empty if outside circle).
void glassPortalSpan(int y, int &x0, int &x1);

// Draw companion eyes directly into LE RGB565 framebuffer (for full static frames / simulator).
void glassDrawCompanionEyes(uint16_t *fb, const GlassEyeParams &ep);

// Render one horizontal band [y0, y0 + h) of the companion eye box directly into BE RGB565 outBe
// (used for ultra-fast partial QSPI eye animation at 50+ FPS without touching full framebuffer).
void glassRenderCompanionBand(int y0, int h, const GlassEyeParams &ep, uint16_t *outBe);

// Prepare per-frame 128-angle caustic ribbon curves + SRAM polar cache (<1.5 ms on ESP32-S3).
void glassBeginFrame(const GlassFrameParams &params);

// Query circular glass span and flat interior span for fast partial-update DMA.
void glassRowSpans(int y, int &glassX0, int &flatX0, int &flatX1, int &glassX1);

// Render one horizontal band [y0, y0 + h) for [x0, x0 + w) into big-endian RGB565 `outBe`.
void glassRenderBand(int y0, int h, int x0, int w, const uint16_t *srcLe, uint16_t *outBe);

// Slide between two LE RGB565 pages while passing both through the physical edge glass lens.
void glassRenderSlideBand(int y0, int h, int x0, int w, const uint16_t *srcA, const uint16_t *srcB,
                          uint8_t axis, int8_t sign, int px, uint16_t *outBe);
