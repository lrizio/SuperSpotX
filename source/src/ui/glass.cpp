#include "glass.h"
#include <Arduino.h>
#include <esp_heap_caps.h>
#include <math.h>
#include <src/misc/cache/instance/lv_image_cache.h>
#include "logtee.h"            // LAST include: from here on Serial is the logging tee (browser log viewer)

namespace glass {

struct Entry { uint16_t w, h; uint32_t rgb, used; lv_image_dsc_t img; };
static const int    MAXFACES = 96;
static const size_t BUDGET   = 2000 * 1024;     // PSRAM for all the pictures together (about 4 MB is free without them)
static const uint32_t KEEPMS = 3000;            // a face drawn this recently may still be waiting to be rendered: never dropped
static Entry* cache[MAXFACES];
static int nCache = 0;
static size_t held = 0;

struct V { float r, g, b; };
static inline V mixv(V c, V d, float t) { return { c.r + (d.r - c.r) * t, c.g + (d.g - c.g) * t, c.b + (d.b - c.b) * t }; }
static inline V scale(V c, float k) { return { c.r * k, c.g * k, c.b * k }; }
static inline V lift(V c, float k) { return { fminf(c.r + k, 255.f), fminf(c.g + k, 255.f), fminf(c.b + k, 255.f) }; }
static inline float smooth(float a, float b, float x) { float t = (x - a) / (b - a); t = t < 0 ? 0 : t > 1 ? 1 : t; return t * t * (3 - 2 * t); }
static inline float sqf(float v) { return v * v; }

static float bellTab[258];                                       // exp(-q) for q = 0 .. 8 (below 0.0004 beyond: invisible)
static inline float bell(float q) { return q >= 8.f ? 0.f : bellTab[(int)(q * 32.f)]; }

int radius(int w, int h) { return (int)fminf(fminf(h * 0.36f, w / 2.f), h / 2.f); }

// The soft parts of the face (body, glow, highlight, sheen) change slowly, so they are worked out on a coarse grid and
// interpolated; only the thin parts (reflection strip, edge, rim) are computed for every pixel.
static const int STEP = 4;
struct Paint {
  V deep, mid, bright, hi, rim, inner;
  float w, h, iw, ih, iGx, iGy, iSheen;
  V soft(float x, float y) const {
    const float u = x * iw, v = y * ih;
    V c = mixv(deep, mid, smooth(0.15f, 1.0f, u * 0.45f + v * 0.55f));
    c = mixv(c, bright, bell(sqf((u - 0.92f) * (1 / 0.48f)) + sqf((v - 1.02f) * (1 / 0.55f))) * 0.95f);      // glow, lower right
    c = mixv(c, hi, bell(sqf((x - w * 0.20f) * iGx) + sqf((y - h * 0.16f) * iGy)) * 0.62f);                  // soft light, upper left
    return mixv(c, V{ 255, 255, 255 }, (1 - smooth(0.50f, 0.56f, (x + y * 1.7f) * iSheen)) * 0.07f);         // diagonal sheen
  }
};

// RGB565 with ordered dithering (smooth shades band badly in 16 bits without it), followed by an 8-bit alpha plane
static bool render(uint16_t* px, uint8_t* alpha, int w, int h, uint32_t rgb) {
  static const uint8_t BAYER[4][4] = { {0, 8, 2, 10}, {12, 4, 14, 6}, {3, 11, 1, 9}, {15, 7, 13, 5} };
  if (bellTab[0] == 0) for (int k = 0; k < 258; k++) bellTab[k] = expf(-(k + 0.5f) / 32.f);
  const V base = { (float)((rgb >> 16) & 255), (float)((rgb >> 8) & 255), (float)(rgb & 255) };
  Paint p;
  p.deep = scale(base, 0.52f); p.mid = scale(base, 0.88f);
  p.bright = { fminf(base.r * 1.55f + 18, 255.f), fminf(base.g * 1.55f + 24, 255.f), fminf(base.b * 1.55f + 18, 255.f) };
  p.hi = lift(p.bright, 60); p.rim = lift(p.bright, 55); p.inner = lift(p.bright, 30);
  p.w = w; p.h = h; p.iw = 1.f / w; p.ih = 1.f / h; p.iGx = 1.f / (w * 0.30f); p.iGy = 1.f / (h * 0.30f); p.iSheen = 1.f / (w + h * 1.7f);

  const int gw = w / STEP + 2;
  V* grid = (V*)heap_caps_malloc(sizeof(V) * gw * 2, MALLOC_CAP_SPIRAM);
  float* fade = (float*)heap_caps_malloc(sizeof(float) * w, MALLOC_CAP_SPIRAM);          // the strip's fade depends on x only
  if (!grid || !fade) { free(grid); free(fade); return false; }
  const float r = radius(w, h), edgeW = fmaxf(8, h * 0.14f), iEdge = fmaxf(6, h * 0.14f);
  for (int i = 0; i < w; i++) { const float x = i + 0.5f; fade[i] = smooth(r * 0.45f, r * 1.5f, x) * (1 - smooth(w * 0.45f, w * 0.92f, x)) * 0.62f; }
  const float iStrip = 1.f / fmaxf(1.2f, h * 0.028f);
  int have = -2;                                                                          // which grid row is in grid[0 .. gw)
  for (int j = 0; j < h; j++) {
    const int gj = j / STEP;
    if (gj != have) {
      if (gj == have + 1) memcpy(grid, grid + gw, sizeof(V) * gw);
      else for (int k = 0; k < gw; k++) grid[k] = p.soft(k * STEP + 0.5f, gj * STEP + 0.5f);
      for (int k = 0; k < gw; k++) grid[gw + k] = p.soft(k * STEP + 0.5f, (gj + 1) * STEP + 0.5f);
      have = gj;
    }
    const float fy = (j % STEP) / (float)STEP, y = j + 0.5f, v = y * p.ih;
    const float qy = fabsf(y - h * 0.5f) - (h * 0.5f - r);
    const float strip = bell(sqf((y - h * 0.115f) * iStrip));
    V left = {0, 0, 0}, step = {0, 0, 0};
    for (int i = 0; i < w; i++) {
      if (i % STEP == 0) {
        const int k = i / STEP;
        left = mixv(grid[k], grid[gw + k], fy);
        const V right = mixv(grid[k + 1], grid[gw + k + 1], fy);
        step = { (right.r - left.r) / STEP, (right.g - left.g) / STEP, (right.b - left.b) / STEP };
      } else { left.r += step.r; left.g += step.g; left.b += step.b; }
      const float x = i + 0.5f;
      // signed distance to the rounded rectangle (negative inside)
      const float qx = fabsf(x - w * 0.5f) - (w * 0.5f - r);
      const float d = ((qx > 0 && qy > 0) ? sqrtf(qx * qx + qy * qy) : fmaxf(qx, qy)) - r;      // the root only in the corners
      const float ins = -d;
      float a = 0.5f - d; a = a < 0 ? 0 : a > 1 ? 1 : a;
      alpha[j * w + i] = (uint8_t)(a * 255 + 0.5f);
      if (a <= 0) { px[j * w + i] = 0; continue; }
      V c = left;
      if (strip > 0.004f) c = mixv(c, V{ 255, 255, 255 }, strip * fade[i]);                      // reflection strip near the top
      if (ins < edgeW) {                                                                          // only near the edge:
        c = scale(c, 1 - 0.34f * (1 - smooth(2, iEdge, ins)));                                    // darker just inside it
        const float rk = 0.38f + 0.50f * (1 - smooth(0.0f, 0.35f, v)) + 0.45f * smooth(0.55f, 1.0f, x * p.iw * 0.5f + v * 0.5f);
        c = mixv(c, p.rim, fminf(bell(sqf((ins - 1.6f) * (1 / 1.25f))) * rk, 1.f));               // bright rim
        c = mixv(c, p.inner, bell(sqf((ins - 5.5f) * (1 / 1.1f))) * 0.16f);
      }
      const float t = BAYER[j & 3][i & 3] * (1.f / 16) + (0.5f - 0.47f);                          // + 0.5: the cast below rounds
      int R = (int)(c.r * (31.f / 255) + t), G = (int)(c.g * (63.f / 255) + t), B = (int)(c.b * (31.f / 255) + t);
      R = R > 31 ? 31 : R; G = G > 63 ? 63 : G; B = B > 31 ? 31 : B;
      px[j * w + i] = (uint16_t)((R << 11) | (G << 5) | B);
    }
  }
  free(grid); free(fade);
  return true;
}

// drop the least recently drawn face; false if every face is too recent to touch
static bool dropOldest(uint32_t now) {
  int old = -1;
  for (int k = 0; k < nCache; k++)
    if (now - cache[k]->used >= KEEPMS && (old < 0 || now - cache[k]->used > now - cache[old]->used)) old = k;
  if (old < 0) return false;
  Entry* e = cache[old];
  lv_image_cache_drop(&e->img);
  held -= e->img.data_size;
  free((void*)e->img.data); free(e);
  cache[old] = cache[--nCache];
  return true;
}

const lv_image_dsc_t* face(int w, int h, uint32_t rgb) {
  if (w < 4 || h < 4) return nullptr;
  const uint32_t now = millis();
  for (int k = 0; k < nCache; k++) {
    Entry& e = *cache[k];
    if (e.w == w && e.h == h && e.rgb == rgb) { e.used = now; return &e.img; }
  }
  const size_t bytes = (size_t)w * h * 3;
  while (nCache >= MAXFACES || held + bytes > BUDGET)
    if (!dropOldest(now)) { if (nCache >= MAXFACES) return nullptr; break; }               // everything is on screen: go over the budget
  Entry* e = (Entry*)heap_caps_calloc(1, sizeof(Entry), MALLOC_CAP_SPIRAM);
  uint8_t* data = (uint8_t*)heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM);
  if (!e || !data || !render((uint16_t*)data, data + (size_t)w * h * 2, w, h, rgb)) { free(e); free(data); return nullptr; }
  e->w = w; e->h = h; e->rgb = rgb; e->used = now;
  e->img.header.magic = LV_IMAGE_HEADER_MAGIC; e->img.header.cf = LV_COLOR_FORMAT_RGB565A8;
  e->img.header.w = w; e->img.header.h = h; e->img.header.stride = w * 2;
  e->img.data_size = bytes; e->img.data = data;
  cache[nCache++] = e; held += bytes;
  Serial.printf("[ui] glass face %dx%d #%06lX: %lu ms (%d kept, %u KB)\n", w, h, (unsigned long)rgb, (unsigned long)(millis() - now), nCache, (unsigned)(held / 1024));
  return &e->img;
}

}  // namespace glass
