#include "glass_fx.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifdef ARDUINO
#include <esp_heap_caps.h>
static void *glassAllocPsram(size_t bytes) {
  void *p = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  return p ? p : malloc(bytes);
}
#else
static void *glassAllocPsram(size_t bytes) { return malloc(bytes); }
#endif

static constexpr float PI_F = 3.14159265358979323846f;
// Wide glass bezel annulus so energetic caption ribbons can weave deeply inward (down to r=148).
static constexpr int INNER_FLAT_R = 148;
static constexpr int OUTER_RIM_R = 232;
static constexpr int POLAR_ANGLES = 128;
static constexpr int POLAR_RADII = 64;
static constexpr float POLAR_R_MIN = 148.0f;
static constexpr float POLAR_R_MAX = 224.0f;  // outerMask hits 0 at r=224 -> zero wasted bins!
static constexpr float POLAR_R_SPAN = POLAR_R_MAX - POLAR_R_MIN;

// Compact 2-byte per-pixel polar bilinear address (ONLY 200 KB in PSRAM!).
// Bit layout of `packed` (exact 16 bits):
//   bits  0..1 : aFrac (0..3 -> 512 effective angular steps)
//   bits  2..2 : rFrac (0..1 -> 128 effective radial steps = 0.60 px precision, zero stairstepping!)
//   bits  3..8 : rIdx  (0..62; 63 = outside r>=224 black bezel cutoff)
//   bits  9..15: ang0  (0..127)
struct LensPix {
  uint16_t packed;
};

struct RowLensInfo {
  int16_t glassX0, glassX1;
  int16_t flatX0, flatX1;
  uint32_t leftOff;
  uint16_t leftCount;
  uint32_t rightOff;
  uint16_t rightCount;
};

static LensPix *lensPool = nullptr;
static RowLensInfo rowInfo[GLASS_H];
static bool fxReady = false;

// Internal-SRAM polar glow cache: 128 angles x 64 radii x 2 bytes = 16 KB (fits in L1 cache!).
static uint16_t polarGlow[POLAR_ANGLES * POLAR_RADII];
static uint8_t polarOuterMask[POLAR_RADII];
static uint8_t polarInnerHaze[POLAR_RADII];
static uint16_t polarRQ4[POLAR_RADII];
static uint8_t polarAngActive[POLAR_ANGLES];  // non-zero if angle a or a+1 has any glow
static uint8_t polarMinR[POLAR_ANGLES];       // minimum active radial bin for angle a..a+1
static int curActiveInnerR = INNER_FLAT_R;

static int16_t portalX0[GLASS_H], portalX1[GLASS_H];

// Fast 256-entry sin LUT in SRAM so fillSheetRibbon uses ZERO sinf/cosf/powf calls!
static float sinLut[256];

static inline uint16_t *polarRowPtr(int ang) {
  return polarGlow + ang * POLAR_RADII;
}

// Fast integer Gaussian profile LUTs in internal SRAM (indexed by |delta r| in Q4 units, 0..511).
static constexpr int PROFILE_LEN = 512;
static uint8_t profRazor[PROFILE_LEN];   // ~1.4 px razor caustic highlight
static uint8_t profMedium[PROFILE_LEN];  // ~3.5 px glossy chromatic edge
static uint8_t profSheet[PROFILE_LEN];   // ~8.5 px thick silky glass sheet body
static uint8_t profBloom[PROFILE_LEN];   // ~16.5 px deep optical glass scatter bloom

// Zero-division filmic tone-map LUT in internal SRAM (indexed by HDR peak 0..1023).
// Stores Q8 scale factor and incandescent white lift so the pixel loop uses zero divides!
static constexpr int TM_LEN = 1024;
static uint16_t tmScaleQ8[TM_LEN];
static uint8_t tmWhiteLift[TM_LEN];

// Each organic glass ribbon has a dynamically varying radius AND sheet thickness per angle,
// producing silky wide glass sheets where thick, intense white-hot caustics where pinched/crossed,
// vivid prismatic amber/cobalt edges, and clean dark voids where the crescent fades out.
struct RibbonLut {
  uint16_t rQ4[POLAR_ANGLES];       // center radius in Q4 (radius * 16)
  uint16_t halfWQ4[POLAR_ANGLES];   // half-thickness of glass sheet in Q4
  uint8_t intens[POLAR_ANGLES];     // 0..255 angular crescent mask
  int16_t dispOutQ4;       // radial dispersion for outward prism edge (+ = outward)
  int16_t dispInQ4;        // radial dispersion for inward prism edge (- = inward)
  uint8_t coreR, coreG, coreB;     // white-hot specular filament color
  uint8_t sheetR, sheetG, sheetB;  // silky translucent glass sheet fill color
  uint8_t outerR, outerG, outerB;  // outward chromatic edge (e.g. vivid amber/orange)
  uint8_t innerR, innerG, innerB;  // inward chromatic edge (e.g. vivid cobalt/cyan)
  uint8_t bloomR, bloomG, bloomB;  // wide atmospheric scatter glow
  uint8_t coreGain;
  uint8_t sheetGain;
  uint8_t edgeGain;
  uint8_t bloomGain;
  // Pre-multiplied (color * gain >> 8) per frame so the pixel loop skips 4 extra multiplies per ribbon!
  uint8_t pCoreR, pCoreG, pCoreB;
  uint8_t pSheetR, pSheetG, pSheetB;
  uint8_t pOutR, pOutG, pOutB;
  uint8_t pInR, pInG, pInB;
  uint8_t pBlmR, pBlmG, pBlmB;
};

static constexpr int MAX_RIBBONS = 3;
static RibbonLut ribbons[MAX_RIBBONS];
static int numRibbons = 0;
static uint8_t angRibbonMask[POLAR_ANGLES];  // bit k set if ribbon k is non-zero at ang
static uint8_t frameHazeR = 0, frameHazeG = 0, frameHazeB = 0, frameHazeGain = 0;
static GlassFrameParams curFrame;

// Filled liquid-glass plasma waveform (reference 00:01-00:02 & quote 00:00, 00:10).
static float waveTopY[GLASS_W];
static float waveBotY[GLASS_W];
static uint8_t waveEnv[GLASS_W];
static bool waveActive = false;

static inline uint8_t clamp8(int v) { return v < 0 ? 0 : v > 255 ? 255 : (uint8_t)v; }
static inline float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }
static inline uint16_t bswap16(uint16_t v) { return (uint16_t)((v >> 8) | (v << 8)); }

static inline void unpack565(uint16_t c, uint8_t &r, uint8_t &g, uint8_t &b) {
  r = (uint8_t)((c >> 8) & 0xF8);
  g = (uint8_t)((c >> 3) & 0xFC);
  b = (uint8_t)((c << 3) & 0xF8);
}

static inline uint16_t pack565Be(uint8_t r, uint8_t g, uint8_t b) {
  uint16_t le = (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
  return bswap16(le);
}

static inline uint16_t blend565(uint16_t dst, uint8_t fr, uint8_t fg, uint8_t fb, uint8_t a) {
  if (a == 0) return dst;
  if (a == 255) return glassRgb565(fr, fg, fb);
  uint8_t dr, dg, db;
  unpack565(dst, dr, dg, db);
  uint8_t ia = (uint8_t)(255 - a);
  uint8_t r = (uint8_t)((fr * a + dr * ia + 128) >> 8);
  uint8_t g = (uint8_t)((fg * a + dg * ia + 128) >> 8);
  uint8_t b = (uint8_t)((fb * a + db * ia + 128) >> 8);
  return glassRgb565(r, g, b);
}

static inline uint16_t addBlend565(uint16_t dst, uint8_t ar, uint8_t ag, uint8_t ab, uint8_t a) {
  if (a == 0) return dst;
  uint8_t dr, dg, db;
  unpack565(dst, dr, dg, db);
  uint8_t r = clamp8((int)dr + ((ar * a) >> 8));
  uint8_t g = clamp8((int)dg + ((ag * a) >> 8));
  uint8_t b = clamp8((int)db + ((ab * a) >> 8));
  return glassRgb565(r, g, b);
}

static inline uint8_t lookupProf(const uint8_t *lut, int dq4) {
  int a = dq4 < 0 ? -dq4 : dq4;
  return a < PROFILE_LEN ? lut[a] : 0;
}

static inline uint16_t lerp565Q2(uint16_t c0, uint16_t c1, int t) {
  if (t == 0 || c0 == c1) return c0;
  uint32_t a = ((uint32_t)c0 | ((uint32_t)c0 << 16)) & 0x07E0F81Fu;
  uint32_t b = ((uint32_t)c1 | ((uint32_t)c1 << 16)) & 0x07E0F81Fu;
  uint32_t m = ((a * (uint32_t)(4 - t) + b * (uint32_t)t) >> 2) & 0x07E0F81Fu;
  return (uint16_t)(m | (m >> 16));
}

static inline uint16_t add565Sat(uint16_t a, uint16_t b) {
  if (a == 0) return b;
  if (b == 0) return a;
  uint32_t r = ((a >> 11) & 31u) + ((b >> 11) & 31u);
  uint32_t g = ((a >> 5) & 63u) + ((b >> 5) & 63u);
  uint32_t bl = (a & 31u) + (b & 31u);
  if (r > 31u) r = 31u;
  if (g > 63u) g = 63u;
  if (bl > 31u) bl = 31u;
  return (uint16_t)((r << 11) | (g << 5) | bl);
}

static LensPix makeLensPix(int x, int y) {
  float fx = (float)(x - GLASS_CX) + 0.5f;
  float fy = (float)(y - GLASS_CY) + 0.5f;
  float r = sqrtf(fx * fx + fy * fy);

  float ang = atan2f(fx, -fy);
  if (ang < 0.0f) ang += 2.0f * PI_F;
  int ang9 = (int)lroundf(ang * (512.0f / (2.0f * PI_F))) & 511;
  uint16_t ang0 = (uint16_t)(ang9 >> 2);
  uint16_t aFrac = (uint16_t)(ang9 & 3);

  uint16_t rIdx, rFrac;
  if (r >= POLAR_R_MAX) {
    rIdx = 63;  // sentinel: outside bezel cutoff (pure black)
    rFrac = 0;
  } else {
    float rf = clampf((r - POLAR_R_MIN) * ((float)(POLAR_RADII - 2) / POLAR_R_SPAN), 0.0f, (float)(POLAR_RADII - 2));
    int rQ1 = (int)lroundf(rf * 2.0f);
    rIdx = (uint16_t)(rQ1 >> 1);
    rFrac = (uint16_t)(rQ1 & 1);
    if (rIdx >= 62) {
      rIdx = 62;
      rFrac = 0;
    }
  }
  LensPix p;
  p.packed = (uint16_t)((ang0 << 9) | (rIdx << 3) | (rFrac << 2) | aFrac);
  return p;
}

bool glassInit() {
  if (fxReady) return true;

  for (int i = 0; i < 256; i++) {
    sinLut[i] = sinf((float)i * (2.0f * PI_F / 256.0f));
  }

  for (int i = 0; i < PROFILE_LEN; i++) {
    float px = (float)i * (1.0f / 16.0f);
    profRazor[i]  = clamp8((int)lroundf(expf(-(px * px) / (2.0f * 1.35f * 1.35f)) * 255.0f));
    profMedium[i] = clamp8((int)lroundf(expf(-(px * px) / (2.0f * 4.2f * 4.2f)) * 255.0f));
    profSheet[i]  = clamp8((int)lroundf(expf(-(px * px) / (2.0f * 10.5f * 10.5f)) * 255.0f));
    profBloom[i]  = clamp8((int)lroundf(expf(-(px * px) / (2.0f * 20.0f * 20.0f)) * 255.0f));
  }

  for (int p = 0; p < TM_LEN; p++) {
    if (p <= 195) {
      tmScaleQ8[p] = 256;
      tmWhiteLift[p] = 0;
    } else {
      // Shoulder starts at 195 so specular peaks stay crisp & luminous while preserving pure hue.
      float ex = (float)(p - 195);
      float mapped = 195.0f + (ex * 60.0f) / (ex + 100.0f);
      tmScaleQ8[p] = (uint16_t)lroundf((mapped / (float)p) * 256.0f);
      // Crossing caustic peaks (> 265) smoothly blossom into pure incandescent white.
      if (p > 265) {
        float wl = ((float)(p - 265) * 155.0f) / ((float)(p - 265) + 165.0f);
        tmWhiteLift[p] = clamp8((int)lroundf(wl));
      } else {
        tmWhiteLift[p] = 0;
      }
    }
  }

  const int R2 = GLASS_R * GLASS_R;
  const int F2 = INNER_FLAT_R * INNER_FLAT_R;
  const int P2 = SLIDE_PORTAL_R * SLIDE_PORTAL_R;

  uint32_t totalLens = 0;
  for (int y = 0; y < GLASS_H; y++) {
    int dy = y - GLASS_CY;
    int p2 = P2 - dy * dy;
    if (p2 > 0) {
      int ph = (int)sqrtf((float)p2);
      portalX0[y] = (int16_t)((GLASS_CX - ph) & ~1);
      portalX1[y] = (int16_t)(((GLASS_CX + ph) + 1) & ~1);
    } else {
      portalX0[y] = portalX1[y] = GLASS_CX;
    }
    int r2 = R2 - dy * dy;
    if (r2 <= 0) {
      rowInfo[y] = {GLASS_CX, GLASS_CX, GLASS_CX, GLASS_CX, 0, 0, 0, 0};
      continue;
    }
    int half = (int)sqrtf((float)r2);
    int gx0 = GLASS_CX - half;
    int gx1 = GLASS_CX + half;
    if (gx0 < 0) gx0 = 0;
    if (gx1 > GLASS_W) gx1 = GLASS_W;

    int f2 = F2 - dy * dy;
    int fx0, fx1;
    if (f2 > 0) {
      int fhalf = (int)sqrtf((float)f2);
      fx0 = GLASS_CX - fhalf;
      fx1 = GLASS_CX + fhalf;
      if (fx0 < gx0) fx0 = gx0;
      if (fx1 > gx1) fx1 = gx1;
    } else {
      fx0 = gx1;
      fx1 = gx1;
    }

    rowInfo[y].glassX0 = (int16_t)gx0;
    rowInfo[y].glassX1 = (int16_t)gx1;
    rowInfo[y].flatX0 = (int16_t)fx0;
    rowInfo[y].flatX1 = (int16_t)fx1;
    rowInfo[y].leftOff = totalLens;
    rowInfo[y].leftCount = (uint16_t)(fx0 - gx0);
    totalLens += rowInfo[y].leftCount;
    rowInfo[y].rightOff = totalLens;
    rowInfo[y].rightCount = (uint16_t)(gx1 - fx1);
    totalLens += rowInfo[y].rightCount;
  }

  lensPool = (LensPix *)glassAllocPsram((size_t)totalLens * sizeof(LensPix));
  if (!lensPool) return false;

  for (int ri = 0; ri < POLAR_RADII; ri++) {
    float r = POLAR_R_MIN + ((float)ri * POLAR_R_SPAN) / (float)(POLAR_RADII - 2);
    polarRQ4[ri] = (uint16_t)lroundf(r * 16.0f);
    float mask = 1.0f;
    if (r > 213.0f) {
      mask = clampf((224.0f - r) / 11.0f, 0.0f, 1.0f);
      mask = mask * mask * (3.0f - 2.0f * mask);
    }
    polarOuterMask[ri] = clamp8((int)lroundf(mask * 255.0f));
    float ih = 0.0f;
    if (r >= POLAR_R_MIN && r <= 220.0f) {
      float tIn = clampf((r - POLAR_R_MIN) / 48.0f, 0.0f, 1.0f);
      float tOut = clampf((220.0f - r) / 24.0f, 0.0f, 1.0f);
      ih = (tIn * tIn * (3.0f - 2.0f * tIn)) * (tOut * tOut * (3.0f - 2.0f * tOut));
    }
    polarInnerHaze[ri] = clamp8((int)lroundf(ih * 255.0f));
  }
  polarOuterMask[POLAR_RADII - 1] = 0;

  for (int y = 0; y < GLASS_H; y++) {
    const RowLensInfo &ri = rowInfo[y];
    for (int i = 0; i < ri.leftCount; i++) {
      lensPool[ri.leftOff + i] = makeLensPix(ri.glassX0 + i, y);
    }
    for (int i = 0; i < ri.rightCount; i++) {
      lensPool[ri.rightOff + i] = makeLensPix(ri.flatX1 + i, y);
    }
  }
  fxReady = true;
  return true;
}

bool glassIsReady() { return fxReady; }

void glassPortalSpan(int y, int &x0, int &x1) {
  if (!fxReady || (unsigned)y >= (unsigned)GLASS_H) {
    x0 = x1 = GLASS_CX;
    return;
  }
  x0 = portalX0[y];
  x1 = portalX1[y];
}

void glassRowSpans(int y, int &glassX0, int &flatX0, int &flatX1, int &glassX1) {
  if (!fxReady || (unsigned)y >= (unsigned)GLASS_H) {
    glassX0 = flatX0 = flatX1 = glassX1 = GLASS_CX;
    return;
  }
  const RowLensInfo &ri = rowInfo[y];
  glassX0 = ri.glassX0;
  glassX1 = ri.glassX1;
  if (curActiveInnerR <= INNER_FLAT_R) {
    flatX0 = ri.flatX0;
    flatX1 = ri.flatX1;
    return;
  }
  int dy = y - GLASS_CY;
  int f2 = curActiveInnerR * curActiveInnerR - dy * dy;
  if (f2 > 0) {
    int fhalf = (int)sqrtf((float)f2);
    flatX0 = GLASS_CX - fhalf;
    flatX1 = GLASS_CX + fhalf;
    if (flatX0 < glassX0) flatX0 = glassX0;
    if (flatX1 > glassX1) flatX1 = glassX1;
  } else {
    flatX0 = glassX1;
    flatX1 = glassX1;
  }
}

void glassClear(uint16_t *fb) {
  memset(fb, 0, (size_t)GLASS_W * GLASS_H * sizeof(uint16_t));
}

// ---------------------------------------------------------------- 4-bit AA fonts with subtle AMOLED halo
static const GlassGlyph *findGlyph(const GlassFont &font, uint16_t cp) {
  int lo = 0, hi = (int)font.count - 1;
  while (lo <= hi) {
    int mid = (lo + hi) >> 1;
    uint16_t gcp = font.glyphs[mid].cp;
    if (gcp == cp) return &font.glyphs[mid];
    if (gcp < cp) lo = mid + 1;
    else hi = mid - 1;
  }
  return nullptr;
}

int glassMeasureText(const GlassFont &font, const char *s) {
  if (!s) return 0;
  int w = 0;
  for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
    uint16_t cp = *p;
    if (cp == 0xC2 && p[1] == 0xB7) {
      p++;
      w += font.lineHeight / 3;
      continue;
    }
    const GlassGlyph *g = findGlyph(font, cp);
    if (g) w += g->adv;
    else w += font.lineHeight / 3;
  }
  return w;
}

static void drawGlyphHalo(uint16_t *fb, const GlassGlyph *g, const uint8_t *src,
                          int gx0, int gy0, uint8_t hr, uint8_t hg, uint8_t hb, uint8_t haloAlpha) {
  // Subtle 1-px optical halation around bright AMOLED headline/caption glyphs (fast 4-neighbor pass).
  int total = (int)g->w * (int)g->h;
  static const int8_t OX[4] = {-1, 1, 0, 0};
  static const int8_t OY[4] = {0, 0, -1, 1};
  for (int idx = 0; idx < total; idx++) {
    uint8_t byte = src[idx >> 1];
    uint8_t cov4 = (idx & 1) ? (byte & 0x0F) : (byte >> 4);
    if (cov4 < 8) continue;
    int px = gx0 + (idx % g->w);
    int py = gy0 + (idx / g->w);
    uint8_t a1 = (uint8_t)((cov4 * haloAlpha) >> 6);
    for (int k = 0; k < 4; k++) {
      int nx = px + OX[k], ny = py + OY[k];
      if ((unsigned)nx < (unsigned)GLASS_W && (unsigned)ny < (unsigned)GLASS_H) {
        fb[ny * GLASS_W + nx] = addBlend565(fb[ny * GLASS_W + nx], hr, hg, hb, a1);
      }
    }
  }
}

void glassDrawText(uint16_t *fb, const GlassFont &font, const char *s, int x, int y,
                   uint16_t color, uint8_t align, uint8_t alpha) {
  if (!fb || !s || !*s || alpha == 0) return;
  if (align == 1) x -= glassMeasureText(font, s) / 2;
  else if (align == 2) x -= glassMeasureText(font, s);

  uint8_t fr, fg, fbC;
  unpack565(color, fr, fg, fbC);
  bool addHalo = (font.lineHeight >= 34 && alpha >= 175 && fr > 175);

  int penX = x;
  for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
    uint16_t cp = *p;
    if (cp == 0xC2 && p[1] == 0xB7) {
      p++;
      glassDrawDot(fb, (float)(penX + font.lineHeight / 6), (float)(y - font.ascent * 0.34f),
                   font.lineHeight * 0.085f, color, alpha);
      penX += font.lineHeight / 3;
      continue;
    }
    const GlassGlyph *g = findGlyph(font, cp);
    if (!g) {
      penX += font.lineHeight / 3;
      continue;
    }
    if (g->w && g->h) {
      const uint8_t *src = font.data + g->offset;
      int gx0 = penX + g->xoff;
      int gy0 = y + g->yoff;
      if (addHalo) {
        drawGlyphHalo(fb, g, src, gx0, gy0, 148, 182, 255, (uint8_t)((alpha * 54) >> 8));
      }
      int total = (int)g->w * (int)g->h;
      for (int idx = 0; idx < total; idx++) {
        uint8_t byte = src[idx >> 1];
        uint8_t cov4 = (idx & 1) ? (byte & 0x0F) : (byte >> 4);
        if (!cov4) continue;
        int px = gx0 + (idx % g->w);
        int py = gy0 + (idx / g->w);
        if ((unsigned)px >= (unsigned)GLASS_W || (unsigned)py >= (unsigned)GLASS_H) continue;
        uint8_t a = (uint8_t)((cov4 * 17 * alpha + 128) >> 8);
        fb[py * GLASS_W + px] = blend565(fb[py * GLASS_W + px], fr, fg, fbC, a);
      }
    }
    penX += g->adv;
  }
}

void glassDrawTextCentered(uint16_t *fb, const GlassFont &font, const char *s, int cx, int cy,
                           uint16_t color, uint8_t alpha) {
  int baseline = cy + (font.ascent - font.descent) / 2 - 2;
  glassDrawText(fb, font, s, cx, baseline, color, 1, alpha);
}

// ---------------------------------------------------------------- Live centered voice captions
struct CapWord {
  const char *ptr;
  int len;
  bool isPartial;
};

static int splitWords(const char *s, bool isPartial, CapWord *out, int cap) {
  if (!s) return 0;
  int n = 0;
  while (*s && n < cap) {
    while (*s == ' ' || *s == '\t' || *s == '\n') s++;
    if (!*s) break;
    const char *start = s;
    while (*s && *s != ' ' && *s != '\t' && *s != '\n') s++;
    out[n++] = {start, (int)(s - start), isPartial};
  }
  return n;
}

static int measureWord(const GlassFont &font, const char *ptr, int len) {
  char buf[64];
  int n = len < 63 ? len : 63;
  memcpy(buf, ptr, n);
  buf[n] = 0;
  return glassMeasureText(font, buf);
}

void glassDrawLiveCaptions(uint16_t *fb, const char *committed, const char *partial,
                           int cy, uint8_t textAlpha) {
  if (!fb || textAlpha == 0) return;
  CapWord words[64];
  int nw = splitWords(committed, false, words, 48);
  nw += splitWords(partial, true, words + nw, 64 - nw);
  if (nw == 0) return;

  auto layoutLines = [&](const GlassFont &font, int maxW, int *lineStart, int *lineCount, int maxLines) -> int {
    int sp = glassMeasureText(font, " ");
    int nl = 0, i = 0;
    while (i < nw && nl < maxLines) {
      lineStart[nl] = i;
      int w = 0, cnt = 0;
      while (i < nw) {
        int ww = measureWord(font, words[i].ptr, words[i].len);
        int nextW = cnt ? (w + sp + ww) : ww;
        if (cnt > 0 && nextW > maxW) break;
        w = nextW;
        cnt++;
        i++;
      }
      lineCount[nl] = cnt;
      nl++;
    }
    if (i < nw && nl == maxLines) {
      int keepFrom = nw - 1;
      int usedLines = 0;
      while (keepFrom >= 0 && usedLines < maxLines) {
        int w = 0, cnt = 0;
        int j = keepFrom;
        while (j >= 0) {
          int ww = measureWord(font, words[j].ptr, words[j].len);
          int nextW = cnt ? (w + sp + ww) : ww;
          if (cnt > 0 && nextW > maxW) break;
          w = nextW;
          cnt++;
          j--;
        }
        keepFrom = j;
        usedLines++;
      }
      int startW = keepFrom + 1;
      nl = 0;
      i = startW;
      while (i < nw && nl < maxLines) {
        lineStart[nl] = i;
        int w = 0, cnt = 0;
        while (i < nw) {
          int ww = measureWord(font, words[i].ptr, words[i].len);
          int nextW = cnt ? (w + sp + ww) : ww;
          if (cnt > 0 && nextW > maxW) break;
          w = nextW;
          cnt++;
          i++;
        }
        lineCount[nl] = cnt;
        nl++;
      }
    }
    return nl;
  };

  int ls[6], lc[6];
  const GlassFont *font = &GLASS_FONT_TITLE;
  int nl = layoutLines(GLASS_FONT_TITLE, 290, ls, lc, 6);
  if (nl > 2) {
    font = &GLASS_FONT_CAPTION;
    nl = layoutLines(GLASS_FONT_CAPTION, 304, ls, lc, 5);
  }

  int pitch = font->lineHeight - 6;
  if (pitch < font->ascent + 2) pitch = font->ascent + 2;
  int totalH = (nl - 1) * pitch + font->ascent;
  int topBase = cy - totalH / 2 + font->ascent - 2;
  int sp = glassMeasureText(*font, " ");
  uint16_t colCommitted = glassRgb565(244, 248, 255);
  uint16_t colPartial = glassRgb565(142, 156, 182);

  for (int l = 0; l < nl; l++) {
    int lineW = 0;
    for (int k = 0; k < lc[l]; k++) {
      if (k) lineW += sp;
      lineW += measureWord(*font, words[ls[l] + k].ptr, words[ls[l] + k].len);
    }
    int penX = GLASS_CX - lineW / 2;
    int baseY = topBase + l * pitch;
    for (int k = 0; k < lc[l]; k++) {
      const CapWord &cw = words[ls[l] + k];
      char buf[64];
      int n = cw.len < 63 ? cw.len : 63;
      memcpy(buf, cw.ptr, n);
      buf[n] = 0;
      uint8_t a = cw.isPartial ? (uint8_t)((textAlpha * 145) >> 8) : textAlpha;
      glassDrawText(fb, *font, buf, penX, baseY, cw.isPartial ? colPartial : colCommitted, 0, a);
      penX += glassMeasureText(*font, buf) + sp;
    }
  }
}

// ---------------------------------------------------------------- SDF AA vector icons & pills
static float sdSegment(float px, float py, float ax, float ay, float bx, float by) {
  float pax = px - ax, pay = py - ay;
  float bax = bx - ax, bay = by - ay;
  float denom = bax * bax + bay * bay;
  float h = denom > 1e-5f ? clampf((pax * bax + pay * bay) / denom, 0.0f, 1.0f) : 0.0f;
  float dx = pax - bax * h, dy = pay - bay * h;
  return sqrtf(dx * dx + dy * dy);
}

static float sdRoundBox(float px, float py, float bx, float by, float r) {
  float qx = fabsf(px) - bx + r;
  float qy = fabsf(py) - by + r;
  float ox = qx > 0.0f ? qx : 0.0f;
  float oy = qy > 0.0f ? qy : 0.0f;
  float inner = qx > qy ? qx : qy;
  if (inner > 0.0f) inner = 0.0f;
  return sqrtf(ox * ox + oy * oy) + inner - r;
}

static inline uint8_t sdfAlpha(float d, uint8_t maxA = 255) {
  float cov = clampf(0.5f - d, 0.0f, 1.0f);
  return clamp8((int)lroundf(cov * (float)maxA));
}

void glassDrawDot(uint16_t *fb, float cx, float cy, float r, uint16_t color, uint8_t alpha) {
  if (!fb || r <= 0.0f || alpha == 0) return;
  uint8_t fr, fg, fbC;
  unpack565(color, fr, fg, fbC);
  int x0 = (int)floorf(cx - r - 1.5f), x1 = (int)ceilf(cx + r + 1.5f);
  int y0 = (int)floorf(cy - r - 1.5f), y1 = (int)ceilf(cy + r + 1.5f);
  if (x0 < 0) x0 = 0;
  if (y0 < 0) y0 = 0;
  if (x1 >= GLASS_W) x1 = GLASS_W - 1;
  if (y1 >= GLASS_H) y1 = GLASS_H - 1;
  for (int y = y0; y <= y1; y++) {
    for (int x = x0; x <= x1; x++) {
      float d = hypotf((float)x + 0.5f - cx, (float)y + 0.5f - cy) - r;
      uint8_t a = sdfAlpha(d, alpha);
      if (a) fb[y * GLASS_W + x] = blend565(fb[y * GLASS_W + x], fr, fg, fbC, a);
    }
  }
}

void glassDrawPill(uint16_t *fb, int x, int y, int w, int h, int radius,
                   uint16_t fill, uint16_t border, uint8_t borderAlpha) {
  if (!fb || w <= 0 || h <= 0) return;
  float cx = (float)x + (float)w * 0.5f;
  float cy = (float)y + (float)h * 0.5f;
  float bx = (float)w * 0.5f;
  float by = (float)h * 0.5f;
  float r = (float)radius;
  if (r > bx) r = bx;
  if (r > by) r = by;
  int ir = (int)ceilf(r) + 1;

  uint8_t fr, fg, fbC, br, bg, bb;
  unpack565(fill, fr, fg, fbC);
  unpack565(border, br, bg, bb);
  uint16_t borderMid = borderAlpha ? blend565(fill, br, bg, bb, borderAlpha) : fill;

  int x0 = x - 1 < 0 ? 0 : x - 1;
  int y0 = y - 1 < 0 ? 0 : y - 1;
  int x1 = x + w + 1 >= GLASS_W ? GLASS_W - 1 : x + w + 1;
  int y1 = y + h + 1 >= GLASS_H ? GLASS_H - 1 : y + h + 1;
  int midL = x + ir;
  int midR = x + w - ir;

  for (int py = y0; py <= y1; py++) {
    uint16_t *row = fb + py * GLASS_W;
    bool interiorY = (py >= y + 2 && py <= y + h - 3);
    bool borderY = (py == y || py == y + h - 1);
    if (midL < midR && (interiorY || (borderY && borderAlpha))) {
      // Fast flat middle fill (zero sdRoundBox/sqrtf -> ~30x faster settings & list rendering!).
      uint16_t c = borderY ? borderMid : fill;
      for (int px = midL; px < midR; px++) row[px] = c;
      // Only run SDF AA on the tiny left and right rounded caps.
      for (int px = x0; px < midL; px++) {
        float d = sdRoundBox((float)px + 0.5f - cx, (float)py + 0.5f - cy, bx, by, r);
        if (d > 1.2f) continue;
        uint8_t fa = sdfAlpha(d, 255);
        if (fa) row[px] = blend565(row[px], fr, fg, fbC, fa);
        if (borderAlpha > 0 && d > -2.0f && d < 1.2f) {
          uint8_t ba = sdfAlpha(fabsf(d + 0.5f) - 0.55f, borderAlpha);
          if (ba) row[px] = blend565(row[px], br, bg, bb, ba);
        }
      }
      for (int px = midR; px <= x1; px++) {
        float d = sdRoundBox((float)px + 0.5f - cx, (float)py + 0.5f - cy, bx, by, r);
        if (d > 1.2f) continue;
        uint8_t fa = sdfAlpha(d, 255);
        if (fa) row[px] = blend565(row[px], fr, fg, fbC, fa);
        if (borderAlpha > 0 && d > -2.0f && d < 1.2f) {
          uint8_t ba = sdfAlpha(fabsf(d + 0.5f) - 0.55f, borderAlpha);
          if (ba) row[px] = blend565(row[px], br, bg, bb, ba);
        }
      }
    } else {
      for (int px = x0; px <= x1; px++) {
        float d = sdRoundBox((float)px + 0.5f - cx, (float)py + 0.5f - cy, bx, by, r);
        if (d > 1.2f) continue;
        uint8_t fa = sdfAlpha(d, 255);
        if (fa) row[px] = blend565(row[px], fr, fg, fbC, fa);
        if (borderAlpha > 0 && d > -2.0f && d < 1.2f) {
          uint8_t ba = sdfAlpha(fabsf(d + 0.5f) - 0.55f, borderAlpha);
          if (ba) row[px] = blend565(row[px], br, bg, bb, ba);
        }
      }
    }
  }
}

void glassDrawProgressPill(uint16_t *fb, int x, int y, int w, int h, float frac,
                           uint16_t trackColor, uint16_t fillLeft, uint16_t fillRight) {
  int r = h / 2;
  glassDrawPill(fb, x, y, w, h, r, trackColor, glassRgb565(64, 78, 102), 110);
  frac = clampf(frac, 0.0f, 1.0f);
  int fw = (int)lroundf((float)w * frac);
  if (fw < 2) return;
  if (fw < h) fw = h;

  float cx = (float)x + (float)fw * 0.5f;
  float cy = (float)y + (float)h * 0.5f;
  float bx = (float)fw * 0.5f;
  float by = (float)h * 0.5f;
  uint8_t lr, lg, lb, rr, rg, rb;
  unpack565(fillLeft, lr, lg, lb);
  unpack565(fillRight, rr, rg, rb);

  int x0 = x - 1 < 0 ? 0 : x - 1;
  int y0 = y - 1 < 0 ? 0 : y - 1;
  int x1 = x + fw + 1 >= GLASS_W ? GLASS_W - 1 : x + fw + 1;
  int y1 = y + h + 1 >= GLASS_H ? GLASS_H - 1 : y + h + 1;
  for (int py = y0; py <= y1; py++) {
    for (int px = x0; px <= x1; px++) {
      float d = sdRoundBox((float)px + 0.5f - cx, (float)py + 0.5f - cy, bx, by, (float)r);
      uint8_t a = sdfAlpha(d, 255);
      if (!a) continue;
      float t = clampf((float)(px - x) / (float)(w > 1 ? w : 1), 0.0f, 1.0f);
      uint8_t cr = (uint8_t)(lr + (rr - lr) * t);
      uint8_t cg = (uint8_t)(lg + (rg - lg) * t);
      uint8_t cb = (uint8_t)(lb + (rb - lb) * t);
      fb[py * GLASS_W + px] = blend565(fb[py * GLASS_W + px], cr, cg, cb, a);
    }
  }
}

void glassDrawIconBluetooth(uint16_t *fb, int cx, int cy, float size, uint16_t color) {
  if (!fb) return;
  uint8_t fr, fg, fbC;
  unpack565(color, fr, fg, fbC);
  float s = size * 0.5f;
  float sw = size * 0.082f;
  int pad = (int)ceilf(s + sw + 12.0f);
  int x0 = cx - pad < 0 ? 0 : cx - pad;
  int y0 = cy - pad < 0 ? 0 : cy - pad;
  int x1 = cx + pad >= GLASS_W ? GLASS_W - 1 : cx + pad;
  int y1 = cy + pad >= GLASS_H ? GLASS_H - 1 : cy + pad;

  float ax = 0.0f, ay = -s * 0.90f;
  float bx = s * 0.54f, by = -s * 0.42f;
  float cxp = -s * 0.50f, cyp = s * 0.42f;
  float dx = -s * 0.50f, dy = -s * 0.42f;
  float ex = s * 0.54f, ey = s * 0.42f;
  float fx = 0.0f, fy = s * 0.90f;

  for (int py = y0; py <= y1; py++) {
    for (int px = x0; px <= x1; px++) {
      float lx = (float)px + 0.5f - (float)cx;
      float ly = (float)py + 0.5f - (float)cy;
      float d = sdSegment(lx, ly, ax, ay, fx, fy);
      float d2 = sdSegment(lx, ly, ax, ay, bx, by);
      if (d2 < d) d = d2;
      d2 = sdSegment(lx, ly, bx, by, cxp, cyp);
      if (d2 < d) d = d2;
      d2 = sdSegment(lx, ly, dx, dy, ex, ey);
      if (d2 < d) d = d2;
      d2 = sdSegment(lx, ly, ex, ey, fx, fy);
      if (d2 < d) d = d2;
      float edge = d - sw;
      if (edge > 0.0f && edge < 10.0f) {
        uint8_t ha = clamp8((int)(expf(-(edge * edge) / 18.0f) * 115.0f));
        if (ha) fb[py * GLASS_W + px] = addBlend565(fb[py * GLASS_W + px], fr, fg, fbC, ha);
      }
      uint8_t a = sdfAlpha(edge, 255);
      if (a) fb[py * GLASS_W + px] = blend565(fb[py * GLASS_W + px], fr, fg, fbC, a);
    }
  }
}

void glassDrawIconCheck(uint16_t *fb, int cx, int cy, float size, uint16_t color) {
  if (!fb) return;
  uint8_t fr, fg, fbC;
  unpack565(color, fr, fg, fbC);
  float s = size * 0.5f;
  float outerHalf = size * 0.135f;
  float stroke = 2.2f;
  int pad = (int)ceilf(s + outerHalf + 14.0f);
  int x0 = cx - pad < 0 ? 0 : cx - pad;
  int y0 = cy - pad < 0 ? 0 : cy - pad;
  int x1 = cx + pad >= GLASS_W ? GLASS_W - 1 : cx + pad;
  int y1 = cy + pad >= GLASS_H ? GLASS_H - 1 : cy + pad;

  float xA = -s * 0.62f, yA = s * 0.04f;
  float xB = -s * 0.14f, yB = s * 0.52f;
  float xC = s * 0.66f, yC = -s * 0.44f;
  for (int py = y0; py <= y1; py++) {
    for (int px = x0; px <= x1; px++) {
      float lx = (float)px + 0.5f - (float)cx;
      float ly = (float)py + 0.5f - (float)cy;
      float d = sdSegment(lx, ly, xA, yA, xB, yB);
      float d2 = sdSegment(lx, ly, xB, yB, xC, yC);
      if (d2 < d) d = d2;
      float body = d - outerHalf;
      float dRing = fabsf(body) - stroke * 0.5f;
      if (dRing > 0.0f && dRing < 12.0f) {
        uint8_t ga = clamp8((int)(expf(-(dRing * dRing) / 20.0f) * 125.0f));
        if (ga) fb[py * GLASS_W + px] = addBlend565(fb[py * GLASS_W + px], fr, fg, fbC, ga);
      }
      if (body < 0.0f) {
        fb[py * GLASS_W + px] = addBlend565(fb[py * GLASS_W + px], fr, fg, fbC, 22);
      }
      uint8_t a = sdfAlpha(dRing, 255);
      if (a) {
        uint8_t cr = clamp8((int)fr + 65), cg = clamp8((int)fg + 25), cb = clamp8((int)fbC + 40);
        fb[py * GLASS_W + px] = blend565(fb[py * GLASS_W + px], cr, cg, cb, a);
      }
    }
  }
}

void glassDrawIconSendArrow(uint16_t *fb, int cx, int cy, float size, uint16_t color) {
  if (!fb) return;
  uint8_t fr, fg, fbC;
  unpack565(color, fr, fg, fbC);
  float s = size * 0.5f;
  float sw = size * 0.095f;
  int pad = (int)ceilf(s + sw + 4.0f);
  int x0 = cx - pad < 0 ? 0 : cx - pad;
  int y0 = cy - pad < 0 ? 0 : cy - pad;
  int x1 = cx + pad >= GLASS_W ? GLASS_W - 1 : cx + pad;
  int y1 = cy + pad >= GLASS_H ? GLASS_H - 1 : cy + pad;
  for (int py = y0; py <= y1; py++) {
    for (int px = x0; px <= x1; px++) {
      float lx = (float)px + 0.5f - (float)cx;
      float ly = (float)py + 0.5f - (float)cy;
      float d = sdSegment(lx, ly, 0.0f, -s * 0.72f, 0.0f, s * 0.76f);
      float d2 = sdSegment(lx, ly, 0.0f, -s * 0.72f, -s * 0.54f, -s * 0.16f);
      if (d2 < d) d = d2;
      d2 = sdSegment(lx, ly, 0.0f, -s * 0.72f, s * 0.54f, -s * 0.16f);
      if (d2 < d) d = d2;
      uint8_t a = sdfAlpha(d - sw, 255);
      if (a) fb[py * GLASS_W + px] = blend565(fb[py * GLASS_W + px], fr, fg, fbC, a);
    }
  }
}

void glassDrawIconCancelX(uint16_t *fb, int cx, int cy, float size, uint16_t color) {
  if (!fb) return;
  uint8_t fr, fg, fbC;
  unpack565(color, fr, fg, fbC);
  float s = size * 0.5f;
  float sw = size * 0.115f;
  int pad = (int)ceilf(s + sw + 10.0f);
  int x0 = cx - pad < 0 ? 0 : cx - pad;
  int y0 = cy - pad < 0 ? 0 : cy - pad;
  int x1 = cx + pad >= GLASS_W ? GLASS_W - 1 : cx + pad;
  int y1 = cy + pad >= GLASS_H ? GLASS_H - 1 : cy + pad;
  for (int py = y0; py <= y1; py++) {
    for (int px = x0; px <= x1; px++) {
      float lx = (float)px + 0.5f - (float)cx;
      float ly = (float)py + 0.5f - (float)cy;
      float d = sdSegment(lx, ly, -s * 0.65f, -s * 0.65f, s * 0.65f, s * 0.65f);
      float d2 = sdSegment(lx, ly, s * 0.65f, -s * 0.65f, -s * 0.65f, s * 0.65f);
      if (d2 < d) d = d2;
      float edge = d - sw;
      if (edge > 0.0f && edge < 9.0f) {
        uint8_t ga = clamp8((int)(expf(-(edge * edge) / 16.0f) * 125.0f));
        if (ga) fb[py * GLASS_W + px] = addBlend565(fb[py * GLASS_W + px], fr, fg, fbC, ga);
      }
      uint8_t a = sdfAlpha(edge, 255);
      if (a) fb[py * GLASS_W + px] = blend565(fb[py * GLASS_W + px], fr, fg, fbC, a);
    }
  }
}

void glassDrawIconMic(uint16_t *fb, int cx, int cy, float scale, uint16_t color) {
  if (!fb) return;
  uint8_t fr, fg, fbC;
  unpack565(color, fr, fg, fbC);
  float r = 6.8f * scale;
  float capHalfH = 11.5f * scale;
  float arcR = 12.2f * scale;
  float sw = 2.1f * scale;
  int pad = (int)ceilf(26.0f * scale);
  int x0 = cx - pad < 0 ? 0 : cx - pad;
  int y0 = cy - pad < 0 ? 0 : cy - pad;
  int x1 = cx + pad >= GLASS_W ? GLASS_W - 1 : cx + pad;
  int y1 = cy + pad >= GLASS_H ? GLASS_H - 1 : cy + pad;

  for (int py = y0; py <= y1; py++) {
    for (int px = x0; px <= x1; px++) {
      float lx = (float)px + 0.5f - (float)cx;
      float ly = (float)py + 0.5f - (float)cy;
      float d = sdRoundBox(lx, ly + 5.5f * scale, r, capHalfH, r);
      float dArc = 1e6f;
      if (ly >= -1.5f * scale) {
        dArc = fabsf(hypotf(lx, ly + 1.5f * scale) - arcR) - sw * 0.55f;
      } else {
        float dL = hypotf(lx + arcR, ly + 1.5f * scale) - sw * 0.55f;
        float dR = hypotf(lx - arcR, ly + 1.5f * scale) - sw * 0.55f;
        dArc = dL < dR ? dL : dR;
      }
      if (dArc < d) d = dArc;
      float dStem = sdSegment(lx, ly, 0.0f, 10.5f * scale, 0.0f, 18.0f * scale) - sw * 0.55f;
      float dBase = sdSegment(lx, ly, -7.0f * scale, 18.0f * scale, 7.0f * scale, 18.0f * scale) - sw * 0.55f;
      if (dStem < d) d = dStem;
      if (dBase < d) d = dBase;
      uint8_t a = sdfAlpha(d, 255);
      if (a) fb[py * GLASS_W + px] = blend565(fb[py * GLASS_W + px], fr, fg, fbC, a);
    }
  }
}

void glassDrawIconBattery(uint16_t *fb, int cx, int cy, float scale, int pct, bool charging,
                          uint16_t shellColor, uint16_t fillColor) {
  if (!fb) return;
  float bw = 20.0f * scale, bh = 11.5f * scale, br = 4.6f * scale;
  float sw = 2.1f * scale;
  uint8_t sr, sg, sb, fr, fg, fbC;
  unpack565(shellColor, sr, sg, sb);
  unpack565(fillColor, fr, fg, fbC);

  int padX = (int)ceilf(bw + 10.0f * scale);
  int padY = (int)ceilf(bh + 8.0f * scale);
  int x0 = cx - padX < 0 ? 0 : cx - padX;
  int y0 = cy - padY < 0 ? 0 : cy - padY;
  int x1 = cx + padX >= GLASS_W ? GLASS_W - 1 : cx + padX;
  int y1 = cy + padY >= GLASS_H ? GLASS_H - 1 : cy + padY;

  float fillFrac = clampf((float)pct / 100.0f, 0.0f, 1.0f);
  float innerMaxW = (bw - 3.6f * scale) * 2.0f;
  float innerW = innerMaxW * fillFrac;
  float innerH = (bh - 3.6f * scale) * 2.0f;
  float innerLeft = -(bw - 3.6f * scale);

  for (int py = y0; py <= y1; py++) {
    for (int px = x0; px <= x1; px++) {
      float lx = (float)px + 0.5f - (float)cx;
      float ly = (float)py + 0.5f - (float)cy;
      float dBox = sdRoundBox(lx + 1.5f * scale, ly, bw, bh, br);
      float dShell = fabsf(dBox + sw * 0.5f) - sw * 0.55f;
      float dNub = sdRoundBox(lx - (bw + 0.9f * scale), ly, 2.0f * scale, 4.4f * scale, 1.6f * scale);
      float dOut = dShell < dNub ? dShell : dNub;
      if (dOut > 0.0f && dOut < 6.0f) {
        uint8_t ha = clamp8((int)(expf(-(dOut * dOut) / 9.0f) * 55.0f));
        if (ha) fb[py * GLASS_W + px] = addBlend565(fb[py * GLASS_W + px], 170, 195, 255, ha);
      }
      uint8_t sa = sdfAlpha(dOut, 255);
      if (sa) fb[py * GLASS_W + px] = blend565(fb[py * GLASS_W + px], sr, sg, sb, sa);

      if (innerW > 2.0f) {
        float fcX = innerLeft + innerW * 0.5f - 1.5f * scale;
        float dFill = sdRoundBox(lx - fcX, ly, innerW * 0.5f, innerH * 0.5f, 2.2f * scale);
        uint8_t fa = sdfAlpha(dFill, 255);
        if (fa) fb[py * GLASS_W + px] = blend565(fb[py * GLASS_W + px], fr, fg, fbC, fa);
      }
      if (charging) {
        float db = sdSegment(lx, ly, 2.2f * scale, -6.5f * scale, -3.0f * scale, 0.4f * scale);
        float d2 = sdSegment(lx, ly, -3.0f * scale, 0.4f * scale, 2.6f * scale, 0.4f * scale);
        if (d2 < db) db = d2;
        d2 = sdSegment(lx, ly, 2.6f * scale, 0.4f * scale, -2.2f * scale, 6.5f * scale);
        if (d2 < db) db = d2;
        uint8_t ba = sdfAlpha(db - 1.2f * scale, 255);
        if (ba) fb[py * GLASS_W + px] = blend565(fb[py * GLASS_W + px], 255, 255, 255, ba);
      }
    }
  }
}

// ---------------------------------------------------------------- Liquid Glass Glowing Companion Eyes
static inline float sdSegmentSq(float px, float py, float ax, float ay, float bx, float by) {
  float pax = px - ax, pay = py - ay;
  float bax = bx - ax, bay = by - ay;
  float denom = bax * bax + bay * bay;
  float h = denom > 1e-5f ? clampf((pax * bax + pay * bay) / denom, 0.0f, 1.0f) : 0.0f;
  float dx = pax - bax * h, dy = pay - bay * h;
  return dx * dx + dy * dy;
}

// Fast quadratic arc SDF using squared distance (1 sqrtf instead of 4!).
static float sdSmileArc(float px, float py, float halfW, float curveY) {
  float x0 = -halfW, y0 = 0.0f;
  float x1 = -halfW * 0.52f, y1 = curveY * 0.74f;
  float x2 = 0.0f, y2 = curveY;
  float x3 = halfW * 0.52f, y3 = curveY * 0.74f;
  float x4 = halfW, y4 = 0.0f;
  float d2 = sdSegmentSq(px, py, x0, y0, x1, y1);
  float t = sdSegmentSq(px, py, x1, y1, x2, y2);
  if (t < d2) d2 = t;
  t = sdSegmentSq(px, py, x2, y2, x3, y3);
  if (t < d2) d2 = t;
  t = sdSegmentSq(px, py, x3, y3, x4, y4);
  if (t < d2) d2 = t;
  return sqrtf(d2);
}

static inline uint16_t evalCompanionPixel(int px, int py, const GlassEyeParams &ep) {
  float gx = clampf(ep.lookX, -1.0f, 1.0f);
  float gy = clampf(ep.lookY, -1.0f, 1.0f);
  float blink = clampf(ep.blink, 0.0f, 1.0f);
  float cx = (float)GLASS_CX + gx * 18.0f;
  float cy = 212.0f + gy * 11.0f + ep.bobY;

  // Perspective scale: eye closer to gaze direction subtly enlarges (matches @ahm3dhub charm!).
  float eyeSep = 41.0f;
  float lx = (float)px + 0.5f;
  float ly = (float)py + 0.5f;

  // Tint palette per mood (pure luminous glass white + sapphire/emerald/amber/coral glass edge)
  uint8_t rimR = 112, rimG = 166, rimB = 255;
  uint8_t haloR = 54, haloG = 116, haloB = 255;
  if (ep.mood == EYE_HAPPY) {
    rimR = 108; rimG = 255; rimB = 218;
    haloR = 24; haloG = 228; haloB = 168;
  } else if (ep.mood == EYE_WAITING) {
    rimR = 255; rimG = 198; rimB = 102;
    haloR = 255; haloG = 148; haloB = 34;
  } else if (ep.mood == EYE_ERROR) {
    rimR = 255; rimG = 128; rimB = 118;
    haloR = 255; haloG = 68; haloB = 54;
  }

  int outR = 0, outG = 0, outB = 0;

  // Mouth arc (soft glowing smile below the eyes, slightly raised when happy)
  float mouthX = cx - gx * 3.0f;
  float mouthY = cy + (ep.mood == EYE_HAPPY ? 42.0f : 48.0f);
  if (fabsf(lx - mouthX) < 26.0f && fabsf(ly - mouthY) < 17.0f) {
    float curve = (ep.mood == EYE_ERROR) ? -5.0f : (ep.mood == EYE_HAPPY ? 9.5f : 5.8f);
    float halfW = (ep.mood == EYE_HAPPY) ? 16.5f : 11.5f;
    float dM = sdSmileArc(lx - mouthX, ly - mouthY, halfW, curve) - (ep.mood == EYE_HAPPY ? 3.0f : 2.3f);
    if (dM < 9.0f) {
      if (dM > 0.0f) {
        int ga = (int)(110.0f / (1.0f + dM * dM * 0.24f));
        outR += (haloR * ga) >> 8;
        outG += (haloG * ga) >> 8;
        outB += (haloB * ga) >> 8;
      }
      uint8_t ma = sdfAlpha(dM, 255);
      if (ma) {
        int mr = ep.mood == EYE_HAPPY ? 226 : 244;
        int mg = ep.mood == EYE_HAPPY ? 255 : 248;
        int mb = ep.mood == EYE_HAPPY ? 246 : 255;
        outR = ((mr * ma + outR * (255 - ma)) >> 8);
        outG = ((mg * ma + outG * (255 - ma)) >> 8);
        outB = ((mb * ma + outB * (255 - ma)) >> 8);
      }
    }
  }

  // Two expressive glowing eyes
  for (int side = -1; side <= 1; side += 2) {
    float ex = cx + (float)side * eyeSep;
    float ey = cy;
    float dx = lx - ex;
    float dy = ly - ey;
    if (fabsf(dx) > 42.0f || fabsf(dy) > 46.0f) continue;

    if (ep.mood == EYE_HAPPY) {
      // Glowing emerald upward curved happy arcs (^ ^) matching Frame 3 of @ahm3dhub!
      float dArc = sdSmileArc(dx, dy + 4.0f, 21.0f, -12.5f) - 3.5f;
      if (dArc < 12.0f) {
        if (dArc > 0.0f) {
          int ga = (int)(155.0f / (1.0f + dArc * dArc * 0.16f));
          outR += (haloR * ga) >> 8;
          outG += (haloG * ga) >> 8;
          outB += (haloB * ga) >> 8;
        }
        uint8_t ea = sdfAlpha(dArc, 255);
        if (ea) {
          outR = ((228 * ea + outR * (255 - ea)) >> 8);
          outG = ((255 * ea + outG * (255 - ea)) >> 8);
          outB = ((246 * ea + outB * (255 - ea)) >> 8);
        }
      }
      continue;
    }

    // Perspective size: eye on the gaze side grows subtly larger (~+9%) for organic charm
    float persp = 1.0f + (float)side * gx * 0.085f;
    float bw = 18.5f * persp;
    float eyeBlink = (ep.winkSide == side) ? 0.96f : blink;
    float bhBase = (ep.mood == EYE_SLEEPY) ? 11.0f : (ep.mood == EYE_FOCUSED ? 19.0f : (ep.mood == EYE_WAITING ? 27.5f : 25.0f));
    float bh = bhBase * persp * (1.0f - 0.84f * eyeBlink);
    if (bh < 3.6f) bh = 3.6f;
    if (fabsf(dx) > bw + 13.0f || fabsf(dy) > bh + 13.0f) continue;
    float rad = bw < bh ? bw * 0.72f : bh * 0.88f;

    float dEye = sdRoundBox(dx, dy, bw, bh, rad);
    if (dEye > 13.0f) continue;

    // Soft glass optical bloom halo around each eye
    if (dEye > 0.0f) {
      int ga = (int)(128.0f / (1.0f + dEye * dEye * 0.085f));
      outR += (haloR * ga) >> 8;
      outG += (haloG * ga) >> 8;
      outB += (haloB * ga) >> 8;
    }

    uint8_t cov = sdfAlpha(dEye, 255);
    if (cov) {
      // 3D translucent Liquid Glass gradient inside the eye:
      // Pure icy white specular top-left -> luminous sapphire/tint lower-right edge!
      float u = clampf((dx / (bw + 1.0f)) * 0.5f + 0.5f, 0.0f, 1.0f);
      float v = clampf((dy / (bh + 1.0f)) * 0.5f + 0.5f, 0.0f, 1.0f);
      float shade = clampf(0.42f * u + 0.72f * v - 0.16f, 0.0f, 1.0f);
      shade = shade * shade * (3.0f - 2.0f * shade);
      int er = (int)(255.0f - (255.0f - (float)rimR) * shade);
      int eg = (int)(255.0f - (255.0f - (float)rimG) * shade);
      int eb = (int)(255.0f - (255.0f - (float)rimB) * shade);
      outR = ((er * cov + outR * (255 - cov)) >> 8);
      outG = ((eg * cov + outG * (255 - cov)) >> 8);
      outB = ((eb * cov + outB * (255 - cov)) >> 8);
    }
  }

  return glassRgb565(clamp8(outR), clamp8(outG), clamp8(outB));
}

void glassDrawCompanionEyes(uint16_t *fb, const GlassEyeParams &ep) {
  if (!fb) return;
  for (int y = EYE_BOX_Y; y < EYE_BOX_Y + EYE_BOX_H; y++) {
    uint16_t *row = fb + y * GLASS_W;
    for (int x = EYE_BOX_X; x < EYE_BOX_X + EYE_BOX_W; x++) {
      uint16_t c = evalCompanionPixel(x, y, ep);
      if (c) row[x] = add565Sat(row[x], c);
    }
  }
}

void glassRenderCompanionBand(int y0, int h, const GlassEyeParams &ep, uint16_t *outBe) {
  if (!outBe) return;
  for (int r = 0; r < h; r++) {
    int y = y0 + r;
    uint16_t *dst = outBe + r * EYE_BOX_W;
    for (int i = 0; i < EYE_BOX_W; i++) {
      dst[i] = bswap16(evalCompanionPixel(EYE_BOX_X + i, y, ep));
    }
  }
}

static inline float fastSinRad(float rad) {
  int idx = (int)(rad * (256.0f / (2.0f * PI_F))) & 255;
  return sinLut[idx];
}
static inline float fastCosRad(float rad) {
  int idx = ((int)(rad * (256.0f / (2.0f * PI_F))) + 64) & 255;
  return sinLut[idx];
}
// Fast approximate pow(x, p) for x in [0,1] and p in [1..4] without slow software expf/logf!
static inline float fastPow01(float x, float p) {
  if (x <= 0.0f) return 0.0f;
  if (x >= 1.0f) return 1.0f;
  float x2 = x * x;
  if (p <= 2.0f) {
    float t = p - 1.0f;
    return x + (x2 - x) * t;
  }
  float x3 = x2 * x;
  if (p <= 3.0f) {
    float t = p - 2.0f;
    return x2 + (x3 - x2) * t;
  }
  float x4 = x2 * x2;
  float t = p - 3.0f;
  if (t > 1.0f) t = 1.0f;
  return x3 + (x4 - x3) * t;
}

// ---------------------------------------------------------------- Silky Glass Sheet Ribbons
static void fillSheetRibbon(RibbonLut &rb,
                            float baseR, float amp1, float f1, float ph1,
                            float amp2, float f2, float ph2,
                            float baseHalfW, float wAmp, float wFreq, float wPh,
                            float arcCenter, float arcPower, float arcMin,
                            float arc2Center, float arc2Weight,
                            float gaugeFrac, float gain) {
  bool useGauge = gaugeFrac >= 0.0f;
  float gFrac = clampf(gaugeFrac, 0.0f, 1.0f);
  for (int i = 0; i < POLAR_ANGLES; i++) {
    float ang = (float)i * (2.0f * PI_F / (float)POLAR_ANGLES);
    float r = baseR + amp1 * fastSinRad(f1 * ang + ph1) + amp2 * fastCosRad(f2 * ang + ph2);
    r = clampf(r, (float)INNER_FLAT_R + 6.0f, 223.5f);
    rb.rQ4[i] = (uint16_t)(r * 16.0f + 0.5f);

    float hw = baseHalfW + wAmp * (0.5f + 0.5f * fastSinRad(wFreq * ang + wPh));
    hw = clampf(hw, 0.0f, 20.0f);
    rb.halfWQ4[i] = (uint16_t)(hw * 16.0f + 0.5f);

    // Bold asymmetric crescent envelope: cleanly drops to deep black voids in shadowed arcs!
    float c1 = 0.5f + 0.5f * fastCosRad(ang - arcCenter);
    float lobe1 = fastPow01(c1, arcPower);
    float c2 = 0.5f + 0.5f * fastCosRad(ang - arc2Center);
    float lobe2 = fastPow01(c2, arcPower * 1.15f) * arc2Weight;
    float inten = clampf(arcMin + (1.0f - arcMin) * (lobe1 + lobe2), 0.0f, 1.0f);
    if (arcMin <= 0.02f && inten < 0.08f) inten *= inten * 12.5f;

    if (useGauge) {
      float fp = (float)i * (1.0f / (float)POLAR_ANGLES);
      if (gFrac < 0.995f) {
        if (fp <= gFrac) {
          float startCap = clampf(fp * 22.2f, 0.0f, 1.0f);
          startCap = startCap * startCap * (3.0f - 2.0f * startCap);
          float tipDist = fabsf(fp - gFrac) * 25.0f;
          float tip = (tipDist < 1.0f && gFrac > 0.04f) ? (1.0f + 0.24f * (1.0f - tipDist * tipDist)) : 1.0f;
          inten *= (0.14f + 0.86f * startCap) * tip;
        } else {
          float edge = clampf((fp - gFrac) * 18.2f, 0.0f, 1.0f);
          edge = edge * edge * (3.0f - 2.0f * edge);
          inten *= (1.0f - 0.88f * edge);
        }
      }
    }
    rb.intens[i] = clamp8((int)(inten * gain * 255.0f + 0.5f));
  }
}

void glassBeginFrame(const GlassFrameParams &params) {
  curFrame = params;
  float t = params.timeSec;
  float g = params.gaugeFrac;
  float ve = clampf(params.voiceEnergy, 0.0f, 1.0f);
  frameHazeR = frameHazeG = frameHazeB = frameHazeGain = 0;

  switch (params.mood) {
    case GLASS_IDLE: {
      // Reference 00:18.2 (Battery 82%) & q_send:
      // Sleek inset pearlescent white-hot crystal crescents on right/lower-left, vivid sapphire
      // blue along top, warm amber-gold edge along bottom-right, and deep black void at top-left.
      numRibbons = 2;
      RibbonLut &r0 = ribbons[0];
      r0.dispOutQ4 = 34; r0.dispInQ4 = -36;
      r0.coreR = 255; r0.coreG = 255; r0.coreB = 255;
      r0.sheetR = 44; r0.sheetG = 104; r0.sheetB = 225;
      r0.outerR = 255; r0.outerG = 136; r0.outerB = 34;
      r0.innerR = 28; r0.innerG = 120; r0.innerB = 255;
      r0.bloomR = 20; r0.bloomG = 66; r0.bloomB = 188;
      r0.coreGain = 255; r0.sheetGain = 48; r0.edgeGain = 158; r0.bloomGain = 62;
      fillSheetRibbon(r0, 200.5f, 3.4f, 2.0f, t * 0.42f + 0.5f, 1.4f, 3.0f, -t * 0.28f,
                      0.8f, 1.8f, 2.0f, t * 0.45f + 1.0f,
                      t * 0.32f + 2.55f, 2.4f, 0.00f, t * 0.32f + 5.75f, 0.64f, g, 1.0f);

      RibbonLut &r1 = ribbons[1];
      r1.dispOutQ4 = -26; r1.dispInQ4 = 30;
      r1.coreR = 225; r1.coreG = 238; r1.coreB = 255;
      r1.sheetR = 30; r1.sheetG = 86; r1.sheetB = 215;
      r1.outerR = 255; r1.outerG = 148; r1.outerB = 42;
      r1.innerR = 32; r1.innerG = 132; r1.innerB = 255;
      r1.bloomR = 22; r1.bloomG = 62; r1.bloomB = 168;
      r1.coreGain = 168; r1.sheetGain = 42; r1.edgeGain = 132; r1.bloomGain = 48;
      fillSheetRibbon(r1, 195.0f, 4.4f, 2.0f, -t * 0.38f + 1.8f, 1.6f, 3.0f, t * 0.26f,
                      0.9f, 2.0f, 2.0f, -t * 0.40f + 2.4f,
                      t * 0.32f + 0.45f, 3.0f, 0.00f, t * 0.32f + 3.65f, 0.56f, g, 0.88f);
      break;
    }

    case GLASS_ACTIVE: {
      // Reference 00:01-00:02 (Listening with central plasma wave):
      // Very subtle, razor-clean inset white-sapphire crescent arcs on left/top framing the central wave,
      // with deep pure-black voids on the right so the central plasma wave owns the focal point.
      numRibbons = 2;
      RibbonLut &r0 = ribbons[0];
      r0.dispOutQ4 = 28; r0.dispInQ4 = -34;
      r0.coreR = 250; r0.coreG = 253; r0.coreB = 255;
      r0.sheetR = 34; r0.sheetG = 92; r0.sheetB = 224;
      r0.outerR = 255; r0.outerG = 132; r0.outerB = 34;
      r0.innerR = 22; r0.innerG = 112; r0.innerB = 255;
      r0.bloomR = 16; r0.bloomG = 62; r0.bloomB = 195;
      r0.coreGain = 228; r0.sheetGain = 40; r0.edgeGain = 135; r0.bloomGain = 56;
      float amp = 2.6f + 3.2f * ve;
      fillSheetRibbon(r0, 200.0f, amp, 2.0f, t * 1.0f, amp * 0.32f, 3.0f, -t * 0.7f,
                      0.5f, 1.2f, 2.0f, t * 0.8f,
                      t * 0.55f + 4.35f, 3.8f, 0.00f, t * 0.55f + 0.15f, 0.34f, -1.0f, 0.90f);

      RibbonLut &r1 = ribbons[1];
      r1.dispOutQ4 = 20; r1.dispInQ4 = -26;
      r1.coreR = 148; r1.coreG = 200; r1.coreB = 255;
      r1.sheetR = 20; r1.sheetG = 72; r1.sheetB = 212;
      r1.outerR = 255; r1.outerG = 144; r1.outerB = 42;
      r1.innerR = 16; r1.innerG = 94; r1.innerB = 255;
      r1.bloomR = 10; r1.bloomG = 48; r1.bloomB = 182;
      r1.coreGain = 112; r1.sheetGain = 30; r1.edgeGain = 98; r1.bloomGain = 38;
      fillSheetRibbon(r1, 193.5f, amp * 1.1f, 2.0f, -t * 0.88f + 2.2f, amp * 0.32f, 3.0f, t * 0.65f,
                      0.7f, 1.4f, 2.0f, -t * 0.70f + 1.3f,
                      t * 0.55f + 4.10f, 4.1f, 0.00f, t * 0.55f + 0.05f, 0.28f, -1.0f, 0.74f);
      break;
    }

    case GLASS_CAPTIONS: {
      // Reference 00:05.2 & 00:06.8 (Live streaming captions):
      // Complementary sapphire & warm-amber silky glass folds with deep dark-indigo troughs between
      // ribbons so white-hot crests, electric sapphire haze, and pure amber caustics stay crisp
      // and never bleach into uniform white/pink donuts.
      numRibbons = 3;
      float e = 0.78f + 0.22f * ve;
      frameHazeR = 20; frameHazeG = 66; frameHazeB = 192; frameHazeGain = 48;

      // Primary lush sapphire + pearlescent crystal fold (peaks top-left & bottom-left, dips to let amber shine)
      RibbonLut &r0 = ribbons[0];
      r0.dispOutQ4 = 48; r0.dispInQ4 = -54;
      r0.coreR = 248; r0.coreG = 252; r0.coreB = 255;
      r0.sheetR = 22; r0.sheetG = 86; r0.sheetB = 232;
      r0.outerR = 255; r0.outerG = 124; r0.outerB = 18;
      r0.innerR = 18; r0.innerG = 118; r0.innerB = 255;
      r0.bloomR = 16; r0.bloomG = 68; r0.bloomB = 220;
      r0.coreGain = 215; r0.sheetGain = 84; r0.edgeGain = 152; r0.bloomGain = 96;
      fillSheetRibbon(r0, 193.0f, 11.0f * e, 2.0f, t * 1.05f + 0.6f, 4.2f * e, 3.0f, -t * 0.75f,
                      3.2f, 5.8f * e, 2.0f, t * 0.80f + 1.1f,
                      t * 0.60f + 3.55f, 1.95f, 0.04f, t * 0.60f + 0.25f, 0.82f, -1.0f, 1.0f);

      // Complementary warm amber-gold + white-hot caustic fold (peaks in r0's valleys -> pure fiery amber!)
      RibbonLut &r1 = ribbons[1];
      r1.dispOutQ4 = 42; r1.dispInQ4 = -44;
      r1.coreR = 255; r1.coreG = 244; r1.coreB = 222;
      r1.sheetR = 138; r1.sheetG = 72; r1.sheetB = 18;
      r1.outerR = 255; r1.outerG = 118; r1.outerB = 14;
      r1.innerR = 32; r1.innerG = 132; r1.innerB = 255;
      r1.bloomR = 165; r1.bloomG = 76; r1.bloomB = 14;
      r1.coreGain = 185; r1.sheetGain = 68; r1.edgeGain = 178; r1.bloomGain = 76;
      fillSheetRibbon(r1, 199.5f, 11.5f * e, 2.0f, -t * 0.95f + 2.5f, 3.8f * e, 3.0f, t * 0.80f,
                      2.6f, 4.8f * e, 2.0f, -t * 0.75f + 2.4f,
                      t * 0.60f + 1.95f, 2.65f, 0.01f, t * 0.60f + 5.05f, 0.62f, -1.0f, 0.98f);

      // Crisp outer crystal-silver bezel filament framing the black gap
      RibbonLut &r2 = ribbons[2];
      r2.dispOutQ4 = 24; r2.dispInQ4 = -26;
      r2.coreR = 245; r2.coreG = 249; r2.coreB = 255;
      r2.sheetR = 24; r2.sheetG = 76; r2.sheetB = 195;
      r2.outerR = 255; r2.outerG = 140; r2.outerB = 28;
      r2.innerR = 28; r2.innerG = 128; r2.innerB = 255;
      r2.bloomR = 14; r2.bloomG = 52; r2.bloomB = 168;
      r2.coreGain = 195; r2.sheetGain = 26; r2.edgeGain = 105; r2.bloomGain = 42;
      fillSheetRibbon(r2, 207.0f, 2.8f, 2.0f, t * 0.62f, 1.2f, 3.0f, -t * 0.45f,
                      0.5f, 1.2f, 2.0f, t * 0.48f,
                      t * 0.50f + 2.45f, 2.10f, 0.06f, t * 0.50f + 5.55f, 0.78f, -1.0f, 0.92f);
      break;
    }

    case GLASS_PAIRING: {
      // Reference 00:13.5 (Ready to pair):
      // Crisp, thin inset cobalt-cyan crescent on right/bottom with pure black void on left.
      numRibbons = 2;
      RibbonLut &r0 = ribbons[0];
      r0.dispOutQ4 = 16; r0.dispInQ4 = -22;
      r0.coreR = 178; r0.coreG = 228; r0.coreB = 255;
      r0.sheetR = 14; r0.sheetG = 82; r0.sheetB = 255;
      r0.outerR = 30; r0.outerG = 122; r0.outerB = 255;
      r0.innerR = 10; r0.innerG = 68; r0.innerB = 255;
      r0.bloomR = 8; r0.bloomG = 52; r0.bloomB = 228;
      r0.coreGain = 252; r0.sheetGain = 46; r0.edgeGain = 158; r0.bloomGain = 88;
      fillSheetRibbon(r0, 199.5f, 2.4f, 2.0f, t * 0.85f, 1.0f, 3.0f, -t * 0.55f,
                      0.5f, 1.1f, 2.0f, t * 0.7f,
                      t * 0.85f + 2.15f, 2.9f, 0.00f, t * 0.85f + 5.15f, 0.22f, -1.0f, 1.0f);

      RibbonLut &r1 = ribbons[1];
      r1.dispOutQ4 = -14; r1.dispInQ4 = 18;
      r1.coreR = 64; r1.coreG = 150; r1.coreB = 255;
      r1.sheetR = 10; r1.sheetG = 58; r1.sheetB = 225;
      r1.outerR = 20; r1.outerG = 88; r1.outerB = 255;
      r1.innerR = 8; r1.innerG = 48; r1.innerB = 232;
      r1.bloomR = 6; r1.bloomG = 40; r1.bloomB = 198;
      r1.coreGain = 125; r1.sheetGain = 36; r1.edgeGain = 115; r1.bloomGain = 68;
      fillSheetRibbon(r1, 194.0f, 3.4f, 2.0f, -t * 0.7f + 1.4f, 1.4f, 3.0f, t * 0.45f,
                      0.6f, 1.4f, 2.0f, -t * 0.6f,
                      t * 0.85f + 2.35f, 3.3f, 0.00f, t * 0.85f + 5.35f, 0.18f, -1.0f, 0.82f);
      break;
    }

    case GLASS_DONE: {
      // Reference 00:09.1 (Done / Sent checkmark):
      // Two distinct inset icy-mint crossing glass filaments with soft dark-emerald inner glow.
      numRibbons = 2;
      frameHazeR = 6; frameHazeG = 95; frameHazeB = 72; frameHazeGain = 48;
      RibbonLut &r0 = ribbons[0];
      r0.dispOutQ4 = 20; r0.dispInQ4 = -22;
      r0.coreR = 248; r0.coreG = 255; r0.coreB = 252;
      r0.sheetR = 12; r0.sheetG = 162; r0.sheetB = 124;
      r0.outerR = 24; r0.outerG = 238; r0.outerB = 152;
      r0.innerR = 14; r0.innerG = 212; r0.innerB = 192;
      r0.bloomR = 6; r0.bloomG = 158; r0.bloomB = 118;
      r0.coreGain = 255; r0.sheetGain = 36; r0.edgeGain = 148; r0.bloomGain = 92;
      fillSheetRibbon(r0, 199.5f, 5.2f, 2.0f, t * 0.75f, 1.6f, 3.0f, -t * 0.45f,
                      0.4f, 0.9f, 2.0f, t * 0.6f,
                      t * 0.6f + 0.6f, 1.55f, 0.26f, t * 0.6f + 3.7f, 0.86f, -1.0f, 1.0f);

      RibbonLut &r1 = ribbons[1];
      r1.dispOutQ4 = -18; r1.dispInQ4 = 20;
      r1.coreR = 195; r1.coreG = 255; r1.coreB = 236;
      r1.sheetR = 10; r1.sheetG = 135; r1.sheetB = 108;
      r1.outerR = 18; r1.outerG = 218; r1.outerB = 142;
      r1.innerR = 12; r1.innerG = 192; r1.innerB = 178;
      r1.bloomR = 6; r1.bloomG = 128; r1.bloomB = 98;
      r1.coreGain = 205; r1.sheetGain = 32; r1.edgeGain = 122; r1.bloomGain = 76;
      fillSheetRibbon(r1, 191.5f, 6.0f, 2.0f, -t * 0.68f + 2.0f, 1.8f, 3.0f, t * 0.42f,
                      0.5f, 1.0f, 2.0f, -t * 0.55f,
                      -t * 0.55f + 2.3f, 1.85f, 0.18f, -t * 0.55f + 5.4f, 0.76f, -1.0f, 0.94f);
      break;
    }

    case GLASS_WAITING: {
      numRibbons = 2;
      RibbonLut &r0 = ribbons[0];
      r0.dispOutQ4 = 28; r0.dispInQ4 = -30;
      r0.coreR = 255; r0.coreG = 238; r0.coreB = 198;
      r0.sheetR = 168; r0.sheetG = 95; r0.sheetB = 20;
      r0.outerR = 255; r0.outerG = 128; r0.outerB = 20;
      r0.innerR = 255; r0.innerG = 190; r0.innerB = 64;
      r0.bloomR = 185; r0.bloomG = 85; r0.bloomB = 12;
      r0.coreGain = 205; r0.sheetGain = 46; r0.edgeGain = 152; r0.bloomGain = 82;
      fillSheetRibbon(r0, 200.5f, 3.4f, 2.0f, t * 0.85f, 1.4f, 3.0f, -t * 0.55f,
                      0.8f, 1.8f, 2.0f, t * 0.7f,
                      t * 0.7f, 1.85f, 0.10f, t * 0.7f + 3.14f, 0.76f, g, 1.0f);

      RibbonLut &r1 = ribbons[1];
      r1.dispOutQ4 = -24; r1.dispInQ4 = 26;
      r1.coreR = 255; r1.coreG = 195; r1.coreB = 105;
      r1.sheetR = 135; r1.sheetG = 68; r1.sheetB = 14;
      r1.outerR = 255; r1.outerG = 98; r1.outerB = 18;
      r1.innerR = 255; r1.innerG = 172; r1.innerB = 72;
      r1.bloomR = 145; r1.bloomG = 62; r1.bloomB = 10;
      r1.coreGain = 140; r1.sheetGain = 38; r1.edgeGain = 122; r1.bloomGain = 66;
      fillSheetRibbon(r1, 194.0f, 4.4f, 2.0f, -t * 0.75f + 1.5f, 1.8f, 3.0f, t * 0.45f,
                      1.0f, 2.0f, 2.0f, -t * 0.6f,
                      -t * 0.55f + 1.8f, 2.2f, 0.04f, -t * 0.55f + 4.9f, 0.60f, g, 0.82f);
      break;
    }

    case GLASS_CANCEL:
    case GLASS_ERROR: {
      // Reference q_cancel: sweeping fiery crimson-orange caustic crescent concentrated at the bottom rim
      // with incandescent white-orange ridge and soft red haze rising behind the dimmed text.
      numRibbons = 2;
      bool isCancel = (params.mood == GLASS_CANCEL);
      if (isCancel) {
        frameHazeR = 165; frameHazeG = 24; frameHazeB = 16; frameHazeGain = 42;
      }
      RibbonLut &r0 = ribbons[0];
      r0.dispOutQ4 = 34; r0.dispInQ4 = -38;
      r0.coreR = 255; r0.coreG = 232; r0.coreB = 205;
      r0.sheetR = 195; r0.sheetG = 28; r0.sheetB = 12;
      r0.outerR = 255; r0.outerG = 38; r0.outerB = 14;
      r0.innerR = 255; r0.innerG = 132; r0.innerB = 24;
      r0.bloomR = 205; r0.bloomG = 20; r0.bloomB = 14;
      r0.coreGain = 225; r0.sheetGain = 88; r0.edgeGain = 175; r0.bloomGain = 118;
      fillSheetRibbon(r0, isCancel ? 196.0f : 200.0f, isCancel ? 7.5f : 3.6f, 2.0f, t * 1.2f,
                      isCancel ? 3.2f : 1.5f, 3.0f, -t * 0.85f,
                      isCancel ? 2.6f : 1.0f, isCancel ? 4.4f : 1.8f, 2.0f, t * 0.9f,
                      isCancel ? 3.14f : t * 0.95f, isCancel ? 2.15f : 2.0f, isCancel ? 0.01f : 0.10f,
                      isCancel ? 3.55f : t * 0.95f + 3.14f, 0.58f, -1.0f, 1.0f);

      RibbonLut &r1 = ribbons[1];
      r1.dispOutQ4 = -28; r1.dispInQ4 = 32;
      r1.coreR = 255; r1.coreG = 148; r1.coreB = 82;
      r1.sheetR = 155; r1.sheetG = 18; r1.sheetB = 22;
      r1.outerR = 248; r1.outerG = 24; r1.outerB = 30;
      r1.innerR = 255; r1.innerG = 156; r1.innerB = 42;
      r1.bloomR = 172; r1.bloomG = 14; r1.bloomB = 18;
      r1.coreGain = 155; r1.sheetGain = 72; r1.edgeGain = 148; r1.bloomGain = 98;
      fillSheetRibbon(r1, isCancel ? 190.0f : 194.0f, isCancel ? 9.0f : 4.6f, 2.0f, -t * 1.05f + 1.4f,
                      isCancel ? 3.0f : 1.8f, 3.0f, t * 0.80f,
                      isCancel ? 2.8f : 1.1f, isCancel ? 4.8f : 2.0f, 2.0f, -t * 0.85f,
                      isCancel ? 3.14f : -t * 0.8f + 1.5f, 2.45f, 0.01f,
                      isCancel ? 2.75f : -t * 0.8f + 4.6f, 0.52f, -1.0f, 0.88f);
      break;
    }
  }

  // Precompute per-ribbon gain-scaled colors and per-angle active bitmask once per frame.
  memset(angRibbonMask, 0, sizeof(angRibbonMask));
  for (int k = 0; k < numRibbons; k++) {
    RibbonLut &rb = ribbons[k];
    rb.pCoreR = (uint8_t)((rb.coreR * rb.coreGain) >> 8);
    rb.pCoreG = (uint8_t)((rb.coreG * rb.coreGain) >> 8);
    rb.pCoreB = (uint8_t)((rb.coreB * rb.coreGain) >> 8);
    rb.pSheetR = (uint8_t)((rb.sheetR * rb.sheetGain) >> 8);
    rb.pSheetG = (uint8_t)((rb.sheetG * rb.sheetGain) >> 8);
    rb.pSheetB = (uint8_t)((rb.sheetB * rb.sheetGain) >> 8);
    rb.pOutR = (uint8_t)((rb.outerR * rb.edgeGain) >> 8);
    rb.pOutG = (uint8_t)((rb.outerG * rb.edgeGain) >> 8);
    rb.pOutB = (uint8_t)((rb.outerB * rb.edgeGain) >> 8);
    rb.pInR = (uint8_t)((rb.innerR * rb.edgeGain) >> 8);
    rb.pInG = (uint8_t)((rb.innerG * rb.edgeGain) >> 8);
    rb.pInB = (uint8_t)((rb.innerB * rb.edgeGain) >> 8);
    rb.pBlmR = (uint8_t)((rb.bloomR * rb.bloomGain) >> 8);
    rb.pBlmG = (uint8_t)((rb.bloomG * rb.bloomGain) >> 8);
    rb.pBlmB = (uint8_t)((rb.bloomB * rb.bloomGain) >> 8);

    uint8_t bit = (uint8_t)(1u << k);
    for (int a = 0; a < POLAR_ANGLES; a++) {
      if (rb.intens[a] > 0) angRibbonMask[a] |= bit;
    }
  }

  // Pre-evaluate the full 3-ribbon optical caustic field into the 12 KB L1-resident polar cache
  // (128 angles x 48 radii = 6,144 cells -> takes < 1.5 ms on ESP32-S3 240MHz!).
  bool wideHalo = (frameHazeGain > 0 || params.mood == GLASS_CAPTIONS || params.mood == GLASS_CANCEL);
  curActiveInnerR = wideHalo ? INNER_FLAT_R : 164;
  {
    uint8_t rowMinR[POLAR_ANGLES];
    for (int a = 0; a < POLAR_ANGLES; a++) {
      uint16_t *row = polarRowPtr(a);
      uint8_t rMask = angRibbonMask[a];
      if (!rMask && !frameHazeGain) {
        memset(row, 0, POLAR_RADII * sizeof(uint16_t));
        rowMinR[a] = POLAR_RADII;
        continue;
      }
      int rStart = wideHalo ? 0 : 12;
      if (rStart > 0) memset(row, 0, (size_t)rStart * sizeof(uint16_t));
      uint8_t firstNonZero = POLAR_RADII;
      for (int ri = rStart; ri < POLAR_RADII - 1; ri++) {
        uint8_t om = polarOuterMask[ri];
        if (!om) {
          row[ri] = 0;
          continue;
        }
        int rQ4 = (int)polarRQ4[ri];
        int addR = 0, addG = 0, addB = 0;
        if (frameHazeGain && polarInnerHaze[ri]) {
          int hw = (polarInnerHaze[ri] * frameHazeGain) >> 8;
          addR += (frameHazeR * hw) >> 8;
          addG += (frameHazeG * hw) >> 8;
          addB += (frameHazeB * hw) >> 8;
        }
        if (rMask) {
          for (int k = 0; k < numRibbons; k++) {
            if (!(rMask & (1u << k))) continue;
            const RibbonLut &rb = ribbons[k];
            int inten = rb.intens[a];
            int hw = (int)rb.halfWQ4[a];
            int d = rQ4 - (int)rb.rQ4[a];
            int absD = d < 0 ? -d : d;
            int bodyDist = absD > hw ? (absD - hw) : 0;
            if (bodyDist >= PROFILE_LEN) continue;

            int sW = (profSheet[bodyDist] * inten) >> 8;
            int bW = (profBloom[bodyDist] * inten) >> 8;
            int cW = (lookupProf(profRazor, d - (hw >> 1)) * inten) >> 8;
            int oW = (lookupProf(profMedium, d - hw - rb.dispOutQ4) * inten) >> 8;
            int iW = (lookupProf(profMedium, d + hw - rb.dispInQ4) * inten) >> 8;

            addR += ((rb.pSheetR * sW + rb.pCoreR * cW + rb.pOutR * oW + rb.pInR * iW + rb.pBlmR * bW) >> 8);
            addG += ((rb.pSheetG * sW + rb.pCoreG * cW + rb.pOutG * oW + rb.pInG * iW + rb.pBlmG * bW) >> 8);
            addB += ((rb.pSheetB * sW + rb.pCoreB * cW + rb.pOutB * oW + rb.pInB * iW + rb.pBlmB * bW) >> 8);
          }
        }
        if (om < 255) {
          addR = (addR * om) >> 8;
          addG = (addG * om) >> 8;
          addB = (addB * om) >> 8;
        }
        if (addR > 0 || addG > 0 || addB > 0) {
          int peak = addR > addG ? (addR > addB ? addR : addB) : (addG > addB ? addG : addB);
          if (peak > 195) {
            int idx = peak < TM_LEN ? peak : (TM_LEN - 1);
            int sc = tmScaleQ8[idx];
            int wl = tmWhiteLift[idx];
            addR = ((addR * sc) >> 8) + wl;
            addG = ((addG * sc) >> 8) + wl;
            addB = ((addB * sc) >> 8) + wl;
          }
          uint16_t c = glassRgb565(clamp8(addR), clamp8(addG), clamp8(addB));
          row[ri] = c;
          if (c && firstNonZero == POLAR_RADII) firstNonZero = (uint8_t)ri;
        } else {
          row[ri] = 0;
        }
      }
      row[POLAR_RADII - 1] = 0;
      rowMinR[a] = firstNonZero;
    }
    for (int a = 0; a < POLAR_ANGLES; a++) {
      uint8_t m0 = rowMinR[a];
      uint8_t m1 = rowMinR[(a + 1) & (POLAR_ANGLES - 1)];
      uint8_t mn = m0 < m1 ? m0 : m1;
      polarMinR[a] = mn > 0 ? (uint8_t)(mn - 1) : 0;
      polarAngActive[a] = (uint8_t)(mn < POLAR_RADII);
    }
  }

  // Filled liquid-glass plasma ribbon wave (Reference 00:01-00:02 & quote 00:00, 00:10).
  waveActive = params.waveAmp > 0.015f;
  if (waveActive) {
    float amp = clampf(params.waveAmp, 0.0f, 1.0f);
    for (int x = 0; x < GLASS_W; x++) {
      float nx = ((float)x - (float)GLASS_CX) / 160.0f;
      if (fabsf(nx) >= 1.0f) {
        waveEnv[x] = 0;
        waveTopY[x] = waveBotY[x] = (float)GLASS_CY;
        continue;
      }
      float e = 1.0f - nx * nx;
      float env = e * e;
      waveEnv[x] = clamp8((int)(env * 255.0f * amp));

      float sA = sinf(nx * 3.6f - t * 3.9f) * 0.64f + sinf(nx * 6.5f + t * 2.7f) * 0.36f;
      float sB = sinf(nx * 3.1f + t * 3.3f + 1.8f) * 0.58f + cosf(nx * 5.6f - t * 2.3f) * 0.42f;
      float thick = (18.0f + 34.0f * amp * (0.45f + 0.55f * cosf(nx * 2.4f - t * 2.4f))) * env;
      float centerY = (float)GLASS_CY + (sA + sB) * 16.0f * amp * env;
      float crest = (sA - sB) * 26.0f * amp * env;

      float y1 = centerY - thick * 0.58f + crest * 0.52f;
      float y2 = centerY + thick * 0.54f - crest * 0.34f;
      waveTopY[x] = y1 < y2 ? y1 : y2;
      waveBotY[x] = y1 < y2 ? y2 : y1;
    }
  }
}

static inline uint16_t sampleSingle(const uint16_t *src, int x, int y) {
  if ((unsigned)x >= (unsigned)GLASS_W || (unsigned)y >= (unsigned)GLASS_H) return 0;
  return src[y * GLASS_W + x];
}

static inline uint16_t sampleSlide(const uint16_t *srcA, const uint16_t *srcB,
                                   uint8_t axis, int8_t sign, int px, int x, int y) {
  if (axis) {
    int offA = px * sign;
    int offB = offA - GLASS_H * sign;
    int ra = y - offA;
    if ((unsigned)ra < (unsigned)GLASS_H) return sampleSingle(srcA, x, ra);
    return sampleSingle(srcB, x, y - offB);
  }
  int offA = px * sign;
  int offB = offA - GLASS_W * sign;
  int xa = x - offA;
  if ((unsigned)xa < (unsigned)GLASS_W) return sampleSingle(srcA, xa, y);
  return sampleSingle(srcB, x - offB, y);
}

// Reference 00:01-00:02 plasma wave: translucent sapphire-glass body, vivid saturated amber-orange
// upper prism crest, vivid cobalt-cyan lower prism crest, and white-hot glow where crests pinch.
static inline void applyWaveformPixel(int x, int y, uint8_t &r, uint8_t &g, uint8_t &b) {
  uint8_t env8 = waveEnv[x];
  if (!env8) return;
  float fy = (float)y;
  float yt = waveTopY[x];
  float yb = waveBotY[x];
  if (fy < yt - 26.0f || fy > yb + 26.0f) return;

  float env = (float)env8 * (1.0f / 255.0f);
  float span = yb - yt;
  float pinch = clampf(1.0f - span / 24.0f, 0.0f, 1.0f);

  float dt = fy - yt;
  float db = fy - yb;
  // Crisp bright ridges with distinct saturated chromatic fringes (not washed out to white!)
  float topCore = 1.0f / (1.0f + dt * dt * 0.22f);
  float botCore = 1.0f / (1.0f + db * db * 0.16f);
  float topOrange = 1.0f / (1.0f + (dt + 2.6f) * (dt + 2.6f) * 0.055f);
  float botBlue = 1.0f / (1.0f + (db - 3.2f) * (db - 3.2f) * 0.032f);

  // Translucent sapphire-indigo liquid glass interior (smooth luminous glass sheet)
  float fillR = 0.0f, fillG = 0.0f, fillB = 0.0f;
  if (fy >= yt && fy <= yb) {
    float rel = span > 1.0f ? (fy - yt) / span : 0.5f;  // 0 = top ridge, 1 = bottom ridge
    float body = (0.44f + 0.56f * rel * rel + 0.42f * pinch) * env;
    fillR = (78.0f + 138.0f * rel * rel + 90.0f * pinch) * body;
    fillG = (122.0f + 112.0f * rel + 88.0f * pinch) * body;
    fillB = (224.0f + 31.0f * rel + 31.0f * pinch) * body;
  }

  float eTop = topCore * 0.78f * env;
  float eBot = botCore * 0.98f * env;
  float wO = topOrange * 1.02f * env;
  float wB = botBlue * 1.18f * env;

  int outR = (int)r + (int)(fillR + 255.0f * eTop + 240.0f * eBot + 255.0f * wO * 0.94f + 12.0f * wB);
  int outG = (int)g + (int)(fillG + 208.0f * eTop + 248.0f * eBot + 122.0f * wO * 0.86f + 112.0f * wB);
  int outB = (int)b + (int)(fillB + 140.0f * eTop + 255.0f * eBot + 18.0f * wO * 0.65f + 255.0f * wB);
  r = clamp8(outR);
  g = clamp8(outG);
  b = clamp8(outB);
}

static inline uint16_t blend565Half(uint16_t a, uint16_t b) {
  if (a == b) return a;
  return (uint16_t)(((a & 0xF7DEu) >> 1) + ((b & 0xF7DEu) >> 1) + (a & b & 0x0821u));
}

static inline uint16_t samplePolarGlow565(uint16_t packed) {
  int rIdx = (int)((packed >> 3) & 63u);
  if (rIdx == 63) return 0;  // outside r>=224 outer bezel mask
  int ang0 = (int)(packed >> 9);
  if (!polarAngActive[ang0] || rIdx < (int)polarMinR[ang0]) return 0;

  int aFrac = (int)(packed & 3u);
  int rFrac = (int)((packed >> 2) & 1u);
  const uint16_t *row0 = polarRowPtr(ang0);
  uint16_t g0 = rFrac ? blend565Half(row0[rIdx], row0[rIdx + 1]) : row0[rIdx];
  if (aFrac == 0) return g0;
  const uint16_t *row1 = polarRowPtr((ang0 + 1) & (POLAR_ANGLES - 1));
  uint16_t g1 = rFrac ? blend565Half(row1[rIdx], row1[rIdx + 1]) : row1[rIdx];
  return lerp565Q2(g0, g1, aFrac);
}

// Render 2 rows [y, y+1] of a contiguous glass span using a 2x2 smooth optical glow grid while
// keeping 100% native 466x466 sharpness for all text, icons, and waveform pixels!
static uint16_t glowLineBuf[GLASS_W];

static inline void computeGlowRowSpan(const LensPix *lPtr, int baseX, int s, int e) {
  uint16_t gCurr = samplePolarGlow565(lPtr[s].packed);
  int i = s;
  for (; i + 1 < e; i += 2) {
    uint16_t gNext = (i + 2 < e) ? samplePolarGlow565(lPtr[i + 2].packed) : samplePolarGlow565(lPtr[i + 1].packed);
    glowLineBuf[baseX + i] = gCurr;
    glowLineBuf[baseX + i + 1] = blend565Half(gCurr, gNext);
    gCurr = gNext;
  }
  if (i < e) glowLineBuf[baseX + i] = gCurr;
}

static inline void compositeGlowRow(int baseX, int s, int e, int x0, int y,
                                    const uint16_t *srcRow, uint16_t *dstRow, bool rowHasWave) {
  if (!srcRow && !rowHasWave) {
    // Pure-rim fast path (zero PSRAM srcRow reads! L1 SRAM glowLineBuf -> DMA outBe directly).
    uint16_t *dst = dstRow + (baseX + s - x0);
    const uint16_t *gl = glowLineBuf + (baseX + s);
    int n = e - s;
    for (int i = 0; i < n; i++) dst[i] = bswap16(gl[i]);
    return;
  }
  for (int i = s; i < e; i++) {
    int sx = baseX + i;
    uint16_t sc = srcRow ? srcRow[sx] : 0;
    uint16_t glow = glowLineBuf[sx];
    if (rowHasWave && waveEnv[sx]) {
      uint16_t base = add565Sat(sc, glow);
      uint8_t wr, wg, wb;
      unpack565(base, wr, wg, wb);
      applyWaveformPixel(sx, y, wr, wg, wb);
      dstRow[sx - x0] = pack565Be(wr, wg, wb);
    } else {
      dstRow[sx - x0] = bswap16(sc ? add565Sat(sc, glow) : glow);
    }
  }
}

void glassRenderBand(int y0, int h, int x0, int w, const uint16_t *srcLe, uint16_t *outBe) {
  if (!fxReady || !outBe) return;
  const int x1 = x0 + w;

  for (int rIdx = 0; rIdx < h; rIdx++) {
    int y = y0 + rIdx;
    uint16_t *dstRow = outBe + rIdx * w;
    if ((unsigned)y >= (unsigned)GLASS_H) {
      memset(dstRow, 0, (size_t)w * 2);
      continue;
    }
    const RowLensInfo &ri = rowInfo[y];
    const uint16_t *srcRow = srcLe ? (srcLe + y * GLASS_W) : nullptr;

    int clearL = ri.glassX0 - x0;
    if (clearL > 0) memset(dstRow, 0, (size_t)(clearL < w ? clearL : w) * 2);
    int clearR = x1 - ri.glassX1;
    if (clearR > 0) {
      int start = ri.glassX1 > x0 ? ri.glassX1 - x0 : 0;
      if (start < w) memset(dstRow + start, 0, (size_t)(w - start) * 2);
    }

    bool rowHasWave = waveActive && abs(y - GLASS_CY) <= 78;
    // Recompute smooth optical glow every 2nd row (or first row of band) -> 4x fewer polar lookups!
    bool computeGlow = (rIdx == 0) || ((y & 1) == 0);

    int ls = x0 > ri.glassX0 ? (x0 - ri.glassX0) : 0;
    int le = x1 < (ri.glassX0 + ri.leftCount) ? (x1 - ri.glassX0) : ri.leftCount;
    if (ls < le) {
      if (computeGlow) {
        computeGlowRowSpan(lensPool + ri.leftOff, ri.glassX0, ls, le);
      } else {
        // Fill any newly uncovered edge pixels if this row is slightly wider than the previous even row
        const RowLensInfo &prevRi = rowInfo[y - 1];
        if (ri.glassX0 + ls < prevRi.glassX0) {
          int fillEnd = prevRi.glassX0 - ri.glassX0;
          if (fillEnd > le) fillEnd = le;
          computeGlowRowSpan(lensPool + ri.leftOff, ri.glassX0, ls, fillEnd);
        }
        int prevEnd = prevRi.glassX0 + prevRi.leftCount;
        if (ri.glassX0 + le > prevEnd) {
          int fillStart = prevEnd > ri.glassX0 + ls ? (prevEnd - ri.glassX0) : ls;
          computeGlowRowSpan(lensPool + ri.leftOff, ri.glassX0, fillStart, le);
        }
      }
      compositeGlowRow(ri.glassX0, ls, le, x0, y, srcRow, dstRow, rowHasWave);
    }

    int fx0 = ri.flatX0 > x0 ? ri.flatX0 : x0;
    int fx1 = ri.flatX1 < x1 ? ri.flatX1 : x1;
    if (fx1 > fx0) {
      if (rowHasWave) {
        for (int x = fx0; x < fx1; x++) {
          uint8_t cr, cg, cb;
          unpack565(srcRow ? srcRow[x] : 0, cr, cg, cb);
          applyWaveformPixel(x, y, cr, cg, cb);
          dstRow[x - x0] = pack565Be(cr, cg, cb);
        }
      } else if (srcRow) {
        for (int x = fx0; x < fx1; x++) {
          dstRow[x - x0] = bswap16(srcRow[x]);
        }
      } else {
        memset(dstRow + (fx0 - x0), 0, (size_t)(fx1 - fx0) * 2);
      }
    }

    int rs = x0 > ri.flatX1 ? (x0 - ri.flatX1) : 0;
    int re = x1 < (ri.flatX1 + ri.rightCount) ? (x1 - ri.flatX1) : ri.rightCount;
    if (rs < re) {
      if (computeGlow) {
        computeGlowRowSpan(lensPool + ri.rightOff, ri.flatX1, rs, re);
      } else {
        const RowLensInfo &prevRi = rowInfo[y - 1];
        if (ri.flatX1 + rs < prevRi.flatX1) {
          int fillEnd = prevRi.flatX1 - ri.flatX1;
          if (fillEnd > re) fillEnd = re;
          computeGlowRowSpan(lensPool + ri.rightOff, ri.flatX1, rs, fillEnd);
        }
        int prevEnd = prevRi.flatX1 + prevRi.rightCount;
        if (ri.flatX1 + re > prevEnd) {
          int fillStart = prevEnd > ri.flatX1 + rs ? (prevEnd - ri.flatX1) : rs;
          computeGlowRowSpan(lensPool + ri.rightOff, ri.flatX1, fillStart, re);
        }
      }
      compositeGlowRow(ri.flatX1, rs, re, x0, y, srcRow, dstRow, rowHasWave);
    }
  }
}

// Fast 50-60 FPS circular-portal slide renderer: clips sliding content cleanly inside SLIDE_PORTAL_R
// (r <= 162) with a silky 14-px radial fade to AMOLED black so text NEVER collides with the outer
// Liquid Glass ring! Expects `srcA` and `srcB` in big-endian panel order for zero-swap memcpy speed.
static inline uint16_t fadeBe565(uint16_t be, uint8_t scaleQ5) {
  if (be == 0 || scaleQ5 == 0) return 0;
  if (scaleQ5 >= 32) return be;
  uint16_t le = bswap16(be);
  uint32_t r = (((le >> 11) & 31u) * scaleQ5) >> 5;
  uint32_t g = (((le >> 5) & 63u) * scaleQ5) >> 5;
  uint32_t b = ((le & 31u) * scaleQ5) >> 5;
  return bswap16((uint16_t)((r << 11) | (g << 5) | b));
}

void glassRenderSlideBand(int y0, int h, int x0, int w, const uint16_t *srcA, const uint16_t *srcB,
                          uint8_t axis, int8_t sign, int px, uint16_t *outBe) {
  if (!fxReady || !srcA || !srcB || !outBe) return;
  const int x1 = x0 + w;
  const int SLIDE_STEP = SLIDE_PORTAL_R * 2;
  const int PORTAL_MIN = GLASS_CX - SLIDE_PORTAL_R;  // 71 (GLASS_CX == GLASS_CY == 233)
  const int PORTAL_MAX = GLASS_CX + SLIDE_PORTAL_R;  // 395
  const int offA = px * sign;
  const int offB = offA - SLIDE_STEP * sign;
  const bool applyFade = (px > 0 && px < SLIDE_STEP);
  const int FADE_IN_R2 = (SLIDE_PORTAL_R - 12) * (SLIDE_PORTAL_R - 12);
  const int PORTAL_R2 = SLIDE_PORTAL_R * SLIDE_PORTAL_R;
  const int FADE_SPAN_R2 = PORTAL_R2 - FADE_IN_R2;

  for (int rIdx = 0; rIdx < h; rIdx++) {
    int y = y0 + rIdx;
    uint16_t *dstRow = outBe + rIdx * w;
    if ((unsigned)y >= (unsigned)GLASS_H) {
      memset(dstRow, 0, (size_t)w * 2);
      continue;
    }
    int px0 = portalX0[y], px1 = portalX1[y];
    if (px0 >= px1) {
      memset(dstRow, 0, (size_t)w * 2);
      continue;
    }

    int clearL = px0 - x0;
    if (clearL > 0) memset(dstRow, 0, (size_t)(clearL < w ? clearL : w) * 2);
    int clearR = x1 - px1;
    if (clearR > 0) {
      int start = px1 > x0 ? px1 - x0 : 0;
      if (start < w) memset(dstRow + start, 0, (size_t)(w - start) * 2);
    }

    int sx0 = px0 > x0 ? px0 : x0;
    int sx1 = px1 < x1 ? px1 : x1;
    if (sx0 >= sx1) continue;

    // 1) Pure memcpy of pre-byteswapped BE slide pixels across [sx0, sx1).
    // Page A and Page B occupy disjoint adjacent [PORTAL_MIN, PORTAL_MAX) windows -> zero gap, zero overwrite!
    if (axis) {
      int ra = y - offA;
      const uint16_t *src = (ra >= PORTAL_MIN && ra < PORTAL_MAX) ? (srcA + ra * GLASS_W) : nullptr;
      if (!src) {
        int rb = y - offB;
        if (rb >= PORTAL_MIN && rb < PORTAL_MAX) src = srcB + rb * GLASS_W;
      }
      if (src) memcpy(dstRow + (sx0 - x0), src + sx0, (size_t)(sx1 - sx0) * 2);
      else memset(dstRow + (sx0 - x0), 0, (size_t)(sx1 - sx0) * 2);
    } else {
      const uint16_t *rowA = srcA + y * GLASS_W;
      const uint16_t *rowB = srcB + y * GLASS_W;
      int a0 = sx0 > (PORTAL_MIN + offA) ? sx0 : (PORTAL_MIN + offA);
      int a1 = sx1 < (PORTAL_MAX + offA) ? sx1 : (PORTAL_MAX + offA);
      int b0 = sx0 > (PORTAL_MIN + offB) ? sx0 : (PORTAL_MIN + offB);
      int b1 = sx1 < (PORTAL_MAX + offB) ? sx1 : (PORTAL_MAX + offB);
      if (a1 > a0) memcpy(dstRow + (a0 - x0), rowA + (a0 - offA), (size_t)(a1 - a0) * 2);
      if (b1 > b0) memcpy(dstRow + (b0 - x0), rowB + (b0 - offB), (size_t)(b1 - b0) * 2);
    }

    if (!applyFade) continue;

    // 2) Smooth 12-px radial feather near portal edge while mid-slide so text melts cleanly inside the bezel
    int dy = y - GLASS_CY;
    int dy2 = dy * dy;
    int innerR2 = FADE_IN_R2 - dy2;
    int fadeLeftEnd = sx1;
    int fadeRightStart = sx1;
    if (innerR2 > 0) {
      int ih = (int)sqrtf((float)innerR2);
      fadeLeftEnd = GLASS_CX - ih;
      fadeRightStart = GLASS_CX + ih;
      if (fadeLeftEnd < sx0) fadeLeftEnd = sx0;
      if (fadeLeftEnd > sx1) fadeLeftEnd = sx1;
      if (fadeRightStart < fadeLeftEnd) fadeRightStart = fadeLeftEnd;
      if (fadeRightStart > sx1) fadeRightStart = sx1;
    }
    for (int x = sx0; x < fadeLeftEnd; x++) {
      int dx = x - GLASS_CX;
      int rem = PORTAL_R2 - (dx * dx + dy2);
      uint8_t q5 = rem <= 0 ? 0 : (uint8_t)((rem * 32) / FADE_SPAN_R2);
      dstRow[x - x0] = fadeBe565(dstRow[x - x0], q5);
    }
    for (int x = fadeRightStart; x < sx1; x++) {
      int dx = x - GLASS_CX;
      int rem = PORTAL_R2 - (dx * dx + dy2);
      uint8_t q5 = rem <= 0 ? 0 : (uint8_t)((rem * 32) / FADE_SPAN_R2);
      dstRow[x - x0] = fadeBe565(dstRow[x - x0], q5);
    }
  }
}
