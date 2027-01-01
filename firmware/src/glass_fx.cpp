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
static constexpr int INNER_FLAT_R = 176;  // inside this radius: zero refraction, fast copy
static constexpr int OUTER_RIM_R = 232;

// Per-pixel LUT entry for the glass lens annulus (r in [INNER_FLAT_R, OUTER_RIM_R]).
// Compact 10-byte struct packed per-row so sequential memory reads stay cache-friendly.
struct LensPix {
  uint16_t x;       // screen x
  int8_t dxR, dyR;  // refraction sample offset for Red channel
  int8_t dxG, dyG;  // refraction sample offset for Green channel
  int8_t dxB, dyB;  // refraction sample offset for Blue channel
  uint8_t angle8;   // 0..255 clockwise from 12 o'clock
  uint8_t rimHi;    // 0..255 crisp outer crystal specular line
  uint8_t rimMid;   // 0..255 secondary inner glass bevel line
  uint8_t glow;     // 0..255 soft colored edge bloom
  uint8_t contentFade;  // 0..255 attenuation of refracted content near very outer edge
};

struct RowLensInfo {
  int16_t glassX0, glassX1;  // full circular glass span [glassX0, glassX1)
  int16_t flatX0, flatX1;    // inner flat span [flatX0, flatX1) (empty if flatX0 >= flatX1)
  uint32_t leftOff;          // index into lensPool for [glassX0, flatX0)
  uint16_t leftCount;
  uint32_t rightOff;         // index into lensPool for [flatX1, glassX1)
  uint16_t rightCount;
};

static LensPix *lensPool = nullptr;
static RowLensInfo rowInfo[GLASS_H];
static bool fxReady = false;

// Per-frame lighting LUT indexed by angle8 (0..255), computed once per frame in glassBeginFrame.
static uint8_t rimHiR[256], rimHiG[256], rimHiB[256];
static uint8_t rimMidR[256], rimMidG[256], rimMidB[256];
static uint8_t glowR[256], glowG[256], glowB[256];
static GlassFrameParams curFrame;

// Waveform per-column precomputed parameters (computed once per frame when waveAmp > 0.01).
static float waveY0[GLASS_W], waveY1[GLASS_W], waveY2[GLASS_W];
static uint8_t waveEnv[GLASS_W];  // 0..255 horizontal envelope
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

// Fast alpha blend of foreground RGB onto LE RGB565 destination pixel (alpha 0..255).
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

static LensPix makeLensPix(int x, int y) {
  float fx = (float)(x - GLASS_CX) + 0.5f;
  float fy = (float)(y - GLASS_CY) + 0.5f;
  float r = sqrtf(fx * fx + fy * fy);
  float invR = r > 0.001f ? 1.0f / r : 0.0f;
  float nx = fx * invR;
  float ny = fy * invR;

  // Angle clockwise from 12 o'clock (0..255).
  float ang = atan2f(fx, -fy);
  if (ang < 0.0f) ang += 2.0f * PI_F;
  uint8_t angle8 = (uint8_t)((int)lroundf(ang * (256.0f / (2.0f * PI_F))) & 255);

  // Normalized position across the glass bezel [0..1].
  float u = clampf((r - (float)INNER_FLAT_R) / (float)(OUTER_RIM_R - INNER_FLAT_R), 0.0f, 1.0f);
  // Convex glass edge pulls content inward toward the rim with refined prismatic dispersion.
  float disp = 22.0f * powf(u, 2.25f);
  auto toDelta = [](float v) -> int8_t {
    int iv = (int)lroundf(v);
    if (iv < -120) iv = -120;
    if (iv > 120) iv = 120;
    return (int8_t)iv;
  };
  // Sampling closer to center (-nx, -ny) stretches & magnifies pixels into the curved glass rim.
  int8_t dxR = toDelta(-nx * disp * 1.18f);
  int8_t dyR = toDelta(-ny * disp * 1.18f);
  int8_t dxG = toDelta(-nx * disp * 1.00f);
  int8_t dyG = toDelta(-ny * disp * 1.00f);
  int8_t dxB = toDelta(-nx * disp * 0.82f);
  int8_t dyB = toDelta(-ny * disp * 0.82f);

  // Three optical glass layers inset ~4 px from hardware bezel edge so the full ring stays visible:
  // 1) Crisp outer specular rim (r ~ 220..226)
  float dHi = (r - 223.0f) / 2.3f;
  float hi = expf(-dHi * dHi);
  // 2) Secondary bevel reflection slightly inward (r ~ 209..218)
  float dMid = (r - 214.0f) / 4.4f;
  float mid = expf(-dMid * dMid);
  // 3) Soft colored glass bloom extending inward (r ~ 182..226)
  float dGlow = (r - 217.0f) / 18.0f;
  float gl = expf(-dGlow * dGlow);

  // Clean outer fade so the glass ring finishes smoothly inside the 466 px circular bezel.
  if (r > 227.0f) {
    float cut = clampf((232.0f - r) / 5.0f, 0.0f, 1.0f);
    hi *= cut;
    mid *= cut;
    gl *= cut;
  }

  // Smoothly fade refracted content right under the outermost rim.
  float fade = 1.0f - clampf((r - 215.0f) / 11.0f, 0.0f, 1.0f);

  LensPix p;
  p.x = (uint16_t)x;
  p.dxR = dxR; p.dyR = dyR;
  p.dxG = dxG; p.dyG = dyG;
  p.dxB = dxB; p.dyB = dyB;
  p.angle8 = angle8;
  p.rimHi = clamp8((int)lroundf(hi * 255.0f));
  p.rimMid = clamp8((int)lroundf(mid * 255.0f));
  p.glow = clamp8((int)lroundf(gl * 255.0f));
  p.contentFade = clamp8((int)lroundf(fade * 255.0f));
  return p;
}

bool glassInit() {
  if (fxReady) return true;
  const int R2 = GLASS_R * GLASS_R;
  const int F2 = INNER_FLAT_R * INNER_FLAT_R;

  uint32_t totalLens = 0;
  for (int y = 0; y < GLASS_H; y++) {
    int dy = y - GLASS_CY;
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

void glassRowSpans(int y, int &glassX0, int &flatX0, int &flatX1, int &glassX1) {
  if (!fxReady || (unsigned)y >= (unsigned)GLASS_H) {
    glassX0 = flatX0 = flatX1 = glassX1 = GLASS_CX;
    return;
  }
  const RowLensInfo &ri = rowInfo[y];
  glassX0 = ri.glassX0;
  flatX0 = ri.flatX0;
  flatX1 = ri.flatX1;
  glassX1 = ri.glassX1;
}

void glassClear(uint16_t *fb) {
  memset(fb, 0, (size_t)GLASS_W * GLASS_H * sizeof(uint16_t));
}

// ---------------------------------------------------------------- 4-bit AA fonts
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
    // Map UTF-8 middle dot (0xC2 0xB7) to '.' or narrow separator
    if (cp == 0xC2 && p[1] == 0xB7) {
      p++;
      cp = '.';
    }
    const GlassGlyph *g = findGlyph(font, cp);
    if (g) w += g->adv;
    else w += font.lineHeight / 3;
  }
  return w;
}

void glassDrawText(uint16_t *fb, const GlassFont &font, const char *s, int x, int y,
                   uint16_t color, uint8_t align, uint8_t alpha) {
  if (!fb || !s || !*s || alpha == 0) return;
  if (align == 1) x -= glassMeasureText(font, s) / 2;
  else if (align == 2) x -= glassMeasureText(font, s);

  uint8_t fr, fg, fbC;
  unpack565(color, fr, fg, fbC);

  int penX = x;
  for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
    uint16_t cp = *p;
    bool isDot = false;
    if (cp == 0xC2 && p[1] == 0xB7) {
      p++;
      isDot = true;
    }
    if (isDot) {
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

// ---------------------------------------------------------------- SDF AA vector helpers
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

  uint8_t fr, fg, fbC, br, bg, bb;
  unpack565(fill, fr, fg, fbC);
  unpack565(border, br, bg, bb);

  int x0 = x - 1 < 0 ? 0 : x - 1;
  int y0 = y - 1 < 0 ? 0 : y - 1;
  int x1 = x + w + 1 >= GLASS_W ? GLASS_W - 1 : x + w + 1;
  int y1 = y + h + 1 >= GLASS_H ? GLASS_H - 1 : y + h + 1;

  for (int py = y0; py <= y1; py++) {
    for (int px = x0; px <= x1; px++) {
      float d = sdRoundBox((float)px + 0.5f - cx, (float)py + 0.5f - cy, bx, by, r);
      if (d > 1.2f) continue;
      uint16_t &dst = fb[py * GLASS_W + px];
      uint8_t fa = sdfAlpha(d, 255);
      if (fa) dst = blend565(dst, fr, fg, fbC, fa);
      if (borderAlpha > 0 && d > -2.0f && d < 1.2f) {
        // Subtle 1.2 px glass rim along top/edge
        float bd = fabsf(d + 0.5f) - 0.55f;
        uint8_t ba = sdfAlpha(bd, borderAlpha);
        if (ba) dst = blend565(dst, br, bg, bb, ba);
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
  float sw = size * 0.085f;
  int pad = (int)ceilf(s + sw + 3.0f);
  int x0 = cx - pad < 0 ? 0 : cx - pad;
  int y0 = cy - pad < 0 ? 0 : cy - pad;
  int x1 = cx + pad >= GLASS_W ? GLASS_W - 1 : cx + pad;
  int y1 = cy + pad >= GLASS_H ? GLASS_H - 1 : cy + pad;

  // Classic crisp Bluetooth rune: spine + upper/lower triangles + crossing arms
  float ax = 0.0f, ay = -s * 0.92f;
  float bx = s * 0.56f, by = -s * 0.42f;
  float cxp = -s * 0.52f, cyp = s * 0.44f;
  float dx = -s * 0.52f, dy = -s * 0.44f;
  float ex = s * 0.56f, ey = s * 0.42f;
  float fx = 0.0f, fy = s * 0.92f;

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
      uint8_t a = sdfAlpha(d - sw, 255);
      if (a) fb[py * GLASS_W + px] = blend565(fb[py * GLASS_W + px], fr, fg, fbC, a);
    }
  }
}

void glassDrawIconCheck(uint16_t *fb, int cx, int cy, float size, uint16_t color) {
  if (!fb) return;
  uint8_t fr, fg, fbC;
  unpack565(color, fr, fg, fbC);
  float s = size * 0.5f;
  float sw = size * 0.105f;
  int pad = (int)ceilf(s + sw + 3.0f);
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
      uint8_t a = sdfAlpha(d - sw, 255);
      if (a) fb[py * GLASS_W + px] = blend565(fb[py * GLASS_W + px], fr, fg, fbC, a);
    }
  }
}

void glassDrawIconMic(uint16_t *fb, int cx, int cy, float scale, uint16_t color) {
  if (!fb) return;
  uint8_t fr, fg, fbC;
  unpack565(color, fr, fg, fbC);
  float r = 7.5f * scale;
  float capHalfH = 12.5f * scale;
  float arcR = 13.5f * scale;
  float sw = 2.1f * scale;
  int pad = (int)ceilf(28.0f * scale);
  int x0 = cx - pad < 0 ? 0 : cx - pad;
  int y0 = cy - pad < 0 ? 0 : cy - pad;
  int x1 = cx + pad >= GLASS_W ? GLASS_W - 1 : cx + pad;
  int y1 = cy + pad >= GLASS_H ? GLASS_H - 1 : cy + pad;

  for (int py = y0; py <= y1; py++) {
    for (int px = x0; px <= x1; px++) {
      float lx = (float)px + 0.5f - (float)cx;
      float ly = (float)py + 0.5f - (float)cy;
      // Capsule body
      float d = sdRoundBox(lx, ly + 6.0f * scale, r, capHalfH, r);
      // U-cradle arc below y = -2*scale
      float dArc = 1e6f;
      if (ly >= -2.0f * scale) {
        dArc = fabsf(hypotf(lx, ly + 2.0f * scale) - arcR) - sw * 0.55f;
      } else {
        float dL = hypotf(lx + arcR, ly + 2.0f * scale) - sw * 0.55f;
        float dR = hypotf(lx - arcR, ly + 2.0f * scale) - sw * 0.55f;
        dArc = dL < dR ? dL : dR;
      }
      if (dArc < d) d = dArc;
      // Stand stem & base
      float dStem = sdSegment(lx, ly, 0.0f, 11.5f * scale, 0.0f, 19.5f * scale) - sw * 0.55f;
      float dBase = sdSegment(lx, ly, -7.5f * scale, 19.5f * scale, 7.5f * scale, 19.5f * scale) - sw * 0.55f;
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
  float bw = 26.0f * scale, bh = 14.0f * scale, br = 4.2f * scale;
  float sw = 1.8f * scale;
  uint8_t sr, sg, sb, fr, fg, fbC;
  unpack565(shellColor, sr, sg, sb);
  unpack565(fillColor, fr, fg, fbC);

  int padX = (int)ceilf(bw + 8.0f * scale);
  int padY = (int)ceilf(bh + 6.0f * scale);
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
      // Outer shell outline
      float dBox = sdRoundBox(lx + 1.5f * scale, ly, bw, bh, br);
      float dShell = fabsf(dBox + sw * 0.5f) - sw * 0.55f;
      // Positive terminal nub on right
      float dNub = sdRoundBox(lx - (bw + 0.6f * scale), ly, 2.2f * scale, 5.2f * scale, 1.6f * scale);
      float dOut = dShell < dNub ? dShell : dNub;
      uint8_t sa = sdfAlpha(dOut, 255);
      if (sa) fb[py * GLASS_W + px] = blend565(fb[py * GLASS_W + px], sr, sg, sb, sa);

      // Inner level fill
      if (innerW > 2.0f) {
        float fcX = innerLeft + innerW * 0.5f - 1.5f * scale;
        float dFill = sdRoundBox(lx - fcX, ly, innerW * 0.5f, innerH * 0.5f, 2.0f * scale);
        uint8_t fa = sdfAlpha(dFill, 255);
        if (fa) fb[py * GLASS_W + px] = blend565(fb[py * GLASS_W + px], fr, fg, fbC, fa);
      }
      // Optional charging bolt overlay
      if (charging) {
        float db = sdSegment(lx, ly, 2.5f * scale, -7.5f * scale, -3.5f * scale, 0.5f * scale);
        float d2 = sdSegment(lx, ly, -3.5f * scale, 0.5f * scale, 3.0f * scale, 0.5f * scale);
        if (d2 < db) db = d2;
        d2 = sdSegment(lx, ly, 3.0f * scale, 0.5f * scale, -2.5f * scale, 7.5f * scale);
        if (d2 < db) db = d2;
        uint8_t ba = sdfAlpha(db - 1.3f * scale, 255);
        if (ba) fb[py * GLASS_W + px] = blend565(fb[py * GLASS_W + px], 255, 255, 255, ba);
      }
    }
  }
}

// ---------------------------------------------------------------- per-frame prism & waveform LUTs
void glassBeginFrame(const GlassFrameParams &params) {
  curFrame = params;
  float t = params.timeSec;

  // Mood base palettes: crisp rim color, secondary bevel, soft bloom, and warm prism accent.
  float hiR = 225, hiG = 236, hiB = 255;
  float midR = 110, midG = 152, midB = 225;
  float glR = 45, glG = 95, glB = 185;
  float accR = 255, accG = 165, accB = 95;   // subtle warm amber chromatic dispersion
  float coolR = 110, coolG = 195, coolB = 255;
  float glowStrength = 0.42f;
  float rotSpeed = 0.45f;

  switch (params.mood) {
    case GLASS_IDLE:
      break;
    case GLASS_ACTIVE:
      hiR = 220; hiG = 242; hiB = 255;
      midR = 72; midG = 165; midB = 255;
      glR = 30; glG = 110; glB = 255;
      accR = 255; accG = 155; accB = 80;
      coolR = 80; coolG = 225; coolB = 255;
      glowStrength = 0.72f + 0.25f * params.pulse;
      rotSpeed = 1.25f;
      break;
    case GLASS_WAITING:
      hiR = 255; hiG = 232; hiB = 195;
      midR = 245; midG = 165; midB = 65;
      glR = 220; glG = 120; glB = 28;
      accR = 255; accG = 215; accB = 135;
      coolR = 255; coolG = 140; coolB = 60;
      glowStrength = 0.70f;
      rotSpeed = 0.85f;
      break;
    case GLASS_DONE:
      hiR = 210; hiG = 255; hiB = 242;
      midR = 52; midG = 235; midB = 185;
      glR = 20; glG = 195; glB = 150;
      accR = 115; accG = 255; accB = 210;
      coolR = 45; coolG = 225; coolB = 215;
      glowStrength = 0.88f;
      rotSpeed = 0.75f;
      break;
    case GLASS_PAIRING:
      hiR = 215; hiG = 235; hiB = 255;
      midR = 55; midG = 140; midB = 255;
      glR = 22; glG = 85; glB = 255;
      accR = 125; accG = 195; accB = 255;
      coolR = 40; coolG = 120; coolB = 255;
      glowStrength = 0.92f;
      rotSpeed = 1.05f;
      break;
    case GLASS_ERROR:
      hiR = 255; hiG = 210; hiB = 205;
      midR = 240; midG = 85; midB = 78;
      glR = 215; glG = 42; glB = 48;
      accR = 255; accG = 130; accB = 90;
      coolR = 235; coolG = 60; coolB = 90;
      glowStrength = 0.75f;
      rotSpeed = 1.1f;
      break;
  }

  float breathe = 0.88f + 0.12f * sinf(t * 2.2f);
  float phaseA = t * rotSpeed;
  float phaseB = -t * (rotSpeed * 0.68f) + 2.3f;
  bool useGauge = params.gaugeFrac >= 0.0f;
  float gFrac = clampf(params.gaugeFrac, 0.0f, 1.0f);

  for (int i = 0; i < 256; i++) {
    float ang = (float)i * (2.0f * PI_F / 256.0f);
    // Two soft rotating specular lobes (cool blue-white + opposite warm prism tint)
    float s1 = 0.5f + 0.5f * cosf(ang - phaseA);
    float s2 = 0.5f + 0.5f * cosf(ang - phaseB);
    float specCool = s1 * s1 * s1;
    float specWarm = s2 * s2 * s2 * s2;

    float arcGain = 1.0f;
    float tipBoost = 0.0f;
    if (useGauge) {
      float fracPos = (float)i / 256.0f;
      if (gFrac >= 0.995f) {
        arcGain = 1.0f;
      } else if (fracPos <= gFrac) {
        // Soft start cap near 12 o'clock so there is no harsh step at 0 deg.
        float startCap = clampf(fracPos / 0.015f, 0.0f, 1.0f);
        arcGain = 0.24f + 0.76f * startCap;
        // Bright prism tip at the leading edge of the usage arc.
        float distTip = fabsf(fracPos - gFrac);
        if (distTip < 0.032f && gFrac > 0.02f) tipBoost = (1.0f - distTip / 0.032f) * 0.65f;
      } else {
        // Unfilled portion stays a refined dark crystal bezel.
        float edge = clampf((fracPos - gFrac) / 0.028f, 0.0f, 1.0f);
        arcGain = 1.0f - 0.76f * edge;
      }
    }

    float g = breathe * arcGain;
    float rH = (hiR * (0.58f + 0.42f * specCool) + accR * (0.28f * specWarm) + 255.0f * tipBoost) * g;
    float gH = (hiG * (0.58f + 0.42f * specCool) + accG * (0.24f * specWarm) + 255.0f * tipBoost) * g;
    float bH = (hiB * (0.62f + 0.38f * specCool) + accB * (0.18f * specWarm) + 255.0f * tipBoost) * g;

    float rM = (midR * (0.55f + 0.45f * specCool) + accR * (0.36f * specWarm)) * g;
    float gM = (midG * (0.55f + 0.45f * specCool) + accG * (0.30f * specWarm)) * g;
    float bM = (midB * (0.60f + 0.40f * specCool) + coolB * (0.25f * specCool)) * g;

    float gs = glowStrength * g * (0.75f + 0.35f * specCool + 0.25f * specWarm);
    float rG = (glR * 0.75f + accR * 0.32f * specWarm + coolR * 0.20f * specCool) * gs;
    float gG = (glG * 0.75f + accG * 0.26f * specWarm + coolG * 0.20f * specCool) * gs;
    float bG = (glB * 0.85f + accB * 0.14f * specWarm + coolB * 0.25f * specCool) * gs;

    rimHiR[i] = clamp8((int)rH);
    rimHiG[i] = clamp8((int)gH);
    rimHiB[i] = clamp8((int)bH);
    rimMidR[i] = clamp8((int)rM);
    rimMidG[i] = clamp8((int)gM);
    rimMidB[i] = clamp8((int)bM);
    glowR[i] = clamp8((int)rG);
    glowG[i] = clamp8((int)gG);
    glowB[i] = clamp8((int)bG);
  }

  // Central aurora plasma ribbon (voice listening / active thinking)
  waveActive = params.waveAmp > 0.015f;
  if (waveActive) {
    float amp = clampf(params.waveAmp, 0.0f, 1.0f);
    for (int x = 0; x < GLASS_W; x++) {
      float nx = ((float)x - (float)GLASS_CX) / 172.0f;  // -1..1 inside core
      float env = clampf(1.0f - nx * nx, 0.0f, 1.0f);
      env = env * env;
      waveEnv[x] = clamp8((int)(env * 255.0f * amp));
      float base = 36.0f * amp * env;
      waveY0[x] = (float)GLASS_CY + base * (0.65f * sinf(nx * 4.2f - t * 5.2f) + 0.35f * sinf(nx * 7.8f + t * 3.4f));
      waveY1[x] = (float)GLASS_CY + base * (0.60f * sinf(nx * 3.5f + t * 4.1f + 1.1f) + 0.40f * cosf(nx * 6.4f - t * 2.8f));
      waveY2[x] = (float)GLASS_CY + base * (0.55f * sinf(nx * 5.1f - t * 3.6f + 2.4f));
    }
  }
}

// Fast sample helper for single canvas or sliding pair.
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

static inline void applyWaveformPixel(int x, int y, uint8_t &r, uint8_t &g, uint8_t &b) {
  uint8_t env = waveEnv[x];
  if (!env) return;
  float fy = (float)y;
  float d0 = fabsf(fy - waveY0[x]);
  float d1 = fabsf(fy - waveY1[x]);
  float d2 = fabsf(fy - waveY2[x]);
  if (d0 > 34.0f && d1 > 34.0f && d2 > 34.0f) return;

  // Luminous white plasma ribbon core + deep sapphire-cyan aurora + subtle warm prism underside
  float core = 1.0f / (1.0f + d0 * d0 * 0.065f);
  float h1 = 1.0f / (1.0f + d1 * d1 * 0.022f);
  float h2 = 1.0f / (1.0f + d2 * d2 * 0.026f);
  float e = (float)env * (1.0f / 255.0f);

  int addR = (int)((255.0f * core + 55.0f * h1 + 195.0f * h2 * 0.30f) * e);
  int addG = (int)((252.0f * core + 150.0f * h1 + 125.0f * h2 * 0.34f) * e);
  int addB = (int)((255.0f * core + 255.0f * h1 + 210.0f * h2 * 0.45f) * e);
  r = clamp8((int)r + addR);
  g = clamp8((int)g + addG);
  b = clamp8((int)b + addB);
}

static inline uint16_t composeLensPixel(const LensPix &lp, int y, uint16_t cR, uint16_t cG, uint16_t cB) {
  uint8_t r = (uint8_t)((cR >> 8) & 0xF8);
  uint8_t g = (uint8_t)((cG >> 3) & 0xFC);
  uint8_t b = (uint8_t)((cB << 3) & 0xF8);

  if (lp.contentFade < 255) {
    r = (uint8_t)((r * lp.contentFade) >> 8);
    g = (uint8_t)((g * lp.contentFade) >> 8);
    b = (uint8_t)((b * lp.contentFade) >> 8);
  }
  if (waveActive && abs(y - GLASS_CY) <= 68) {
    applyWaveformPixel(lp.x, y, r, g, b);
  }

  uint8_t ang = lp.angle8;
  int outR = (int)r + ((rimHiR[ang] * lp.rimHi + rimMidR[ang] * lp.rimMid + glowR[ang] * lp.glow) >> 8);
  int outG = (int)g + ((rimHiG[ang] * lp.rimHi + rimMidG[ang] * lp.rimMid + glowG[ang] * lp.glow) >> 8);
  int outB = (int)b + ((rimHiB[ang] * lp.rimHi + rimMidB[ang] * lp.rimMid + glowB[ang] * lp.glow) >> 8);
  return pack565Be(clamp8(outR), clamp8(outG), clamp8(outB));
}

void glassRenderBand(int y0, int h, int x0, int w, const uint16_t *srcLe, uint16_t *outBe) {
  if (!fxReady || !srcLe || !outBe) return;
  const int x1 = x0 + w;
  const int refScale = curFrame.refractStrength;

  for (int rIdx = 0; rIdx < h; rIdx++) {
    int y = y0 + rIdx;
    uint16_t *dstRow = outBe + rIdx * w;
    if ((unsigned)y >= (unsigned)GLASS_H) {
      memset(dstRow, 0, (size_t)w * 2);
      continue;
    }
    const RowLensInfo &ri = rowInfo[y];
    const uint16_t *srcRow = srcLe + y * GLASS_W;

    // Clear margins outside the circular glass
    int clearL = ri.glassX0 - x0;
    if (clearL > 0) memset(dstRow, 0, (size_t)(clearL < w ? clearL : w) * 2);
    int clearR = x1 - ri.glassX1;
    if (clearR > 0) {
      int start = ri.glassX1 > x0 ? ri.glassX1 - x0 : 0;
      if (start < w) memset(dstRow + start, 0, (size_t)(w - start) * 2);
    }

    // 1) Left glass lens segment
    for (int i = 0; i < ri.leftCount; i++) {
      const LensPix &lp = lensPool[ri.leftOff + i];
      int sx = lp.x;
      if (sx < x0 || sx >= x1) continue;
      uint16_t cR, cG, cB;
      if (refScale == 255) {
        cR = sampleSingle(srcLe, sx + lp.dxR, y + lp.dyR);
        cG = sampleSingle(srcLe, sx + lp.dxG, y + lp.dyG);
        cB = sampleSingle(srcLe, sx + lp.dxB, y + lp.dyB);
      } else if (refScale == 0) {
        cR = cG = cB = srcRow[sx];
      } else {
        cR = sampleSingle(srcLe, sx + ((lp.dxR * refScale) >> 8), y + ((lp.dyR * refScale) >> 8));
        cG = sampleSingle(srcLe, sx + ((lp.dxG * refScale) >> 8), y + ((lp.dyG * refScale) >> 8));
        cB = sampleSingle(srcLe, sx + ((lp.dxB * refScale) >> 8), y + ((lp.dyB * refScale) >> 8));
      }
      dstRow[sx - x0] = composeLensPixel(lp, y, cR, cG, cB);
    }

    // 2) Inner flat core (fast path: zero refraction!)
    int fx0 = ri.flatX0 > x0 ? ri.flatX0 : x0;
    int fx1 = ri.flatX1 < x1 ? ri.flatX1 : x1;
    if (fx1 > fx0) {
      if (waveActive && abs(y - GLASS_CY) <= 68) {
        for (int x = fx0; x < fx1; x++) {
          uint8_t cr, cg, cb;
          unpack565(srcRow[x], cr, cg, cb);
          applyWaveformPixel(x, y, cr, cg, cb);
          dstRow[x - x0] = pack565Be(cr, cg, cb);
        }
      } else {
        for (int x = fx0; x < fx1; x++) {
          dstRow[x - x0] = bswap16(srcRow[x]);
        }
      }
    }

    // 3) Right glass lens segment
    for (int i = 0; i < ri.rightCount; i++) {
      const LensPix &lp = lensPool[ri.rightOff + i];
      int sx = lp.x;
      if (sx < x0 || sx >= x1) continue;
      uint16_t cR, cG, cB;
      if (refScale == 255) {
        cR = sampleSingle(srcLe, sx + lp.dxR, y + lp.dyR);
        cG = sampleSingle(srcLe, sx + lp.dxG, y + lp.dyG);
        cB = sampleSingle(srcLe, sx + lp.dxB, y + lp.dyB);
      } else if (refScale == 0) {
        cR = cG = cB = srcRow[sx];
      } else {
        cR = sampleSingle(srcLe, sx + ((lp.dxR * refScale) >> 8), y + ((lp.dyR * refScale) >> 8));
        cG = sampleSingle(srcLe, sx + ((lp.dxG * refScale) >> 8), y + ((lp.dyG * refScale) >> 8));
        cB = sampleSingle(srcLe, sx + ((lp.dxB * refScale) >> 8), y + ((lp.dyB * refScale) >> 8));
      }
      dstRow[sx - x0] = composeLensPixel(lp, y, cR, cG, cB);
    }
  }
}

void glassRenderSlideBand(int y0, int h, int x0, int w, const uint16_t *srcA, const uint16_t *srcB,
                          uint8_t axis, int8_t sign, int px, uint16_t *outBe) {
  if (!fxReady || !srcA || !srcB || !outBe) return;
  const int x1 = x0 + w;

  for (int rIdx = 0; rIdx < h; rIdx++) {
    int y = y0 + rIdx;
    uint16_t *dstRow = outBe + rIdx * w;
    if ((unsigned)y >= (unsigned)GLASS_H) {
      memset(dstRow, 0, (size_t)w * 2);
      continue;
    }
    const RowLensInfo &ri = rowInfo[y];

    int clearL = ri.glassX0 - x0;
    if (clearL > 0) memset(dstRow, 0, (size_t)(clearL < w ? clearL : w) * 2);
    int clearR = x1 - ri.glassX1;
    if (clearR > 0) {
      int start = ri.glassX1 > x0 ? ri.glassX1 - x0 : 0;
      if (start < w) memset(dstRow + start, 0, (size_t)(w - start) * 2);
    }

    for (int i = 0; i < ri.leftCount; i++) {
      const LensPix &lp = lensPool[ri.leftOff + i];
      int sx = lp.x;
      if (sx < x0 || sx >= x1) continue;
      uint16_t cR = sampleSlide(srcA, srcB, axis, sign, px, sx + lp.dxR, y + lp.dyR);
      uint16_t cG = sampleSlide(srcA, srcB, axis, sign, px, sx + lp.dxG, y + lp.dyG);
      uint16_t cB = sampleSlide(srcA, srcB, axis, sign, px, sx + lp.dxB, y + lp.dyB);
      dstRow[sx - x0] = composeLensPixel(lp, y, cR, cG, cB);
    }

    int fx0 = ri.flatX0 > x0 ? ri.flatX0 : x0;
    int fx1 = ri.flatX1 < x1 ? ri.flatX1 : x1;
    for (int x = fx0; x < fx1; x++) {
      dstRow[x - x0] = bswap16(sampleSlide(srcA, srcB, axis, sign, px, x, y));
    }

    for (int i = 0; i < ri.rightCount; i++) {
      const LensPix &lp = lensPool[ri.rightOff + i];
      int sx = lp.x;
      if (sx < x0 || sx >= x1) continue;
      uint16_t cR = sampleSlide(srcA, srcB, axis, sign, px, sx + lp.dxR, y + lp.dyR);
      uint16_t cG = sampleSlide(srcA, srcB, axis, sign, px, sx + lp.dxG, y + lp.dyG);
      uint16_t cB = sampleSlide(srcA, srcB, axis, sign, px, sx + lp.dxB, y + lp.dyB);
      dstRow[sx - x0] = composeLensPixel(lp, y, cR, cG, cB);
    }
  }
}
