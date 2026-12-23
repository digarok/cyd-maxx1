// Maxx-1 VJ engine.
//
// One engine, many scenes. Every frame:
//   1. WARP   the previous low-res frame (160x100) through a zoom/rotate/swirl mesh and fade it (video feedback)
//   2. LAYERS each active scene injects into that buffer: full-screen fields (plasma, tunnel...) or vector geometry
//   3. UPSCALE to the 320x240 palette canvas with smoothing, then redraw the vector geometry crisp on top
//   4. PALETTE drifts between saturated palettes on its own clock, with a brightness kick on the beat
//   5. PUSH   a task on the other CPU core converts the canvas through the palette and streams it to the LCD
//             by DMA, timed against the panel's refresh so it never tears, while this core warps the next frame
// A scene is just {layer, warp parameters}. Scene changes cross-fade the layer weights and the warp
// parameters, so any scene melts into any other.
#pragma once
#pragma GCC optimize("O2")
#include <Arduino.h>
#include <math.h>
#include "display.h"
#include "tempo.h"
#include "poltab.h"

extern LGFX lcd;
extern Tempo tempo;

namespace vj {

constexpr int VW = 320, VH = 240;                // full-screen canvas, 256 colours
constexpr int LW = 160, LH = 120;                // feedback buffer
static int inset = 0;                            // rows at top and bottom left alone for the HUD (0 = full screen)
constexpr int CELL = 10, GX = LW / CELL, GY = LH / CELL;
constexpr float TAU = 6.2831853f;

static uint8_t *fbA = nullptr, *fbB = nullptr;   // feedback ping-pong
static uint8_t* cb = nullptr;                    // 320x240 canvas (palette indices)
static uint16_t lut[256];                        // palette as wire-order RGB565
constexpr int PUSH_ROWS = 20;                    // canvas columns per DMA chunk
static uint16_t* dmaBuf[2] = {nullptr, nullptr};
static SemaphoreHandle_t goSem, doneSem;
// radT / angT (polar lookup for the low-res buffer) are constants in flash: see poltab.h
static int8_t sinT[256];
static uint8_t invT[256], shadeT[256];           // tunnel depth / centre shading by radius
static uint8_t sqrtT[2560], fallT[2560];         // by (distance^2 >> 4)
static float t = 0, dt = 0.033f;

// ------------------------------------------------------------------ vector layer plumbing
struct Seg { int16_t x0, y0, x1, y1; uint8_t c; };
constexpr int MAXSEG = 720;
static Seg segs[MAXSEG];
static int nseg = 0;
static uint8_t* lo = nullptr;                    // low-res buffer the layers are currently drawing into

static void IRAM_ATTR loLine(float x0, float y0, float x1, float y1, int v) {
  float dx = x1 - x0, dy = y1 - y0;
  int n = (int)fmaxf(fabsf(dx), fabsf(dy)) + 1;
  if (n > 400) return;
  int32_t x = (int32_t)(x0 * 65536), y = (int32_t)(y0 * 65536);
  int32_t sx = (int32_t)(dx * 65536 / n), sy = (int32_t)(dy * 65536 / n);
  for (int i = 0; i <= n; i++) {
    int xi = x >> 16, yi = y >> 16;
    if ((unsigned)xi < LW && (unsigned)yi < LH) {
      uint8_t* p = &lo[yi * LW + xi];
      if (*p < v) *p = v;
    }
    x += sx; y += sy;
  }
}

static void IRAM_ATTR hiLine(int x0, int y0, int x1, int y1, uint8_t c) {
  int dx = x1 - x0, dy = y1 - y0;
  int n = max(abs(dx), abs(dy));
  if (n == 0) n = 1;
  int32_t x = (x0 << 16) + 32768, y = (y0 << 16) + 32768;
  int32_t sx = (dx << 16) / n, sy = (dy << 16) / n;
  for (int i = 0; i <= n; i++) {
    int xi = x >> 16, yi = y >> 16;
    if ((unsigned)xi < VW - 1 && (unsigned)yi < VH - 1) {     // 2x2 pen: a solid two-pixel stroke
      uint8_t* p = cb + yi * VW + xi;
      p[0] = p[1] = p[VW] = p[VW + 1] = c;
    }
    x += sx; y += sy;
  }
}

constexpr int GLOW = 130;                        // trail brightness as a fraction (/256) of the line's own

// A line in video-window coordinates: glows into the feedback buffer now, drawn crisp after the upscale.
static void line(float x0, float y0, float x1, float y1, int c) {
  if (c < 6) return;
  if (c > 255) c = 255;
  if (fabsf(x0) > 2000 || fabsf(y0) > 2000 || fabsf(x1) > 2000 || fabsf(y1) > 2000) return;
  // The glow/trail a line leaves behind is capped in the dark, saturated part of the palette, so the
  // crisp line drawn on top always reads as light-on-dark.
  loLine(x0 * 0.5f, y0 * 0.5f, x1 * 0.5f, y1 * 0.5f, (c * GLOW) >> 8);
  if (nseg < MAXSEG) segs[nseg++] = {(int16_t)x0, (int16_t)y0, (int16_t)x1, (int16_t)y1, (uint8_t)c};
}

struct Rot { float m[9]; };
static Rot rotYPR(float yaw, float pitch, float roll) {
  float cy = cosf(yaw), sy = sinf(yaw), cp = cosf(pitch), sp = sinf(pitch), cr = cosf(roll), sr = sinf(roll);
  // R = Rz(roll) * Rx(pitch) * Ry(yaw)
  return {{cr * cy - sr * sp * sy, -sr * cp, cr * sy + sr * sp * cy,
           sr * cy + cr * sp * sy, cr * cp, sr * sy - cr * sp * cy,
           -cp * sy, sp, cp * cy}};
}
static inline void xform(const Rot& R, float x, float y, float z, float& ox, float& oy, float& oz) {
  ox = R.m[0] * x + R.m[1] * y + R.m[2] * z;
  oy = R.m[3] * x + R.m[4] * y + R.m[5] * z;
  oz = R.m[6] * x + R.m[7] * y + R.m[8] * z;
}

static inline void blendPx(uint8_t* d, int f, int m) { *d += ((f - *d) * m) >> 8; }

// ------------------------------------------------------------------ scene 0: the MAXX logo
// Letter outlines on a 5x5 grid (y up), extruded into 3D.
static const float LOGO_PT[][2] = {
  // M
  {0, 0}, {0, 5}, {1.1f, 5}, {2.5f, 2.4f}, {3.9f, 5}, {5, 5}, {5, 0}, {3.9f, 0}, {3.9f, 3.4f}, {2.5f, 0.8f}, {1.1f, 3.4f}, {1.1f, 0},
  // A outline, A hole
  {0, 0}, {1.9f, 5}, {3.1f, 5}, {5, 0}, {3.85f, 0}, {3.45f, 1.1f}, {1.55f, 1.1f}, {1.15f, 0},
  {1.95f, 2.1f}, {3.05f, 2.1f}, {2.5f, 3.55f},
  // X
  {0, 0}, {1.3f, 0}, {2.5f, 1.65f}, {3.7f, 0}, {5, 0}, {3.15f, 2.5f}, {5, 5}, {3.7f, 5}, {2.5f, 3.35f}, {1.3f, 5}, {0, 5}, {1.85f, 2.5f},
};
struct Loop { uint8_t start, count; float xoff; };
static const Loop LOGO_LOOP[] = {{0, 12, 0}, {12, 8, 5.7f}, {20, 3, 5.7f}, {23, 12, 11.4f}, {23, 12, 17.1f}};
constexpr float LOGO_HALF_W = 11.05f, LOGO_DZ = 0.14f;

static void lyLogo(float w) {
  float mt = tempo.mt, p = tempo.pulse;
  float yaw = 0.75f * sinf(mt * 0.785f);                 // sways over 8 beats
  float cyc = fmodf(mt, 32.0f);
  if (cyc > 28) { float e = (cyc - 28) * 0.25f; yaw += TAU * e * e * (3 - 2 * e); }   // full spin every 32 beats
  Rot R = rotYPR(yaw, 0.42f * sinf(mt * 0.37f), 0.2f * sinf(mt * 0.23f + 1));
  float s = (0.4f + 0.6f * w) * (1 + 0.16f * p);
  float ox = 160 + 44 * sinf(mt * 0.31f), oy = 120 + 34 * sinf(mt * 0.47f + 1);
  bool frontNear = R.m[8] > 0;
  int cNear = (int)(255 * w), cFar = (int)(190 * w), cSide = (int)(225 * w);

  // Lines are queued as usual, then this layer's slice of the queue is sorted far-to-near so nearer
  // lines land on top. Depth keys live on the stack: static storage here would eat into the heap
  // the video buffers need.
  constexpr int MAXD = 160;
  int16_t key[MAXD];
  int first = nseg, nd = 0;
  auto add = [&](float x0, float y0, float x1, float y1, float z, int c) {
    int before = nseg;
    line(x0, y0, x1, y1, c);
    if (nseg > before && nd < MAXD) key[nd++] = (int16_t)(z * 2000);
  };
  for (const Loop& L : LOGO_LOOP) {
    float fx[12], fy[12], fz[12], bx[12], by[12], bz[12];
    for (int i = 0; i < L.count; i++) {
      float x = (LOGO_PT[L.start + i][0] + L.xoff - LOGO_HALF_W) / LOGO_HALF_W * s;
      float y = -(LOGO_PT[L.start + i][1] - 2.5f) / LOGO_HALF_W * s;
      float X, Y, Z, k;
      xform(R, x, y, -LOGO_DZ * s, X, Y, Z);
      k = 330.0f / (Z + 3.0f); fx[i] = ox + X * k; fy[i] = oy + Y * k; fz[i] = Z;
      xform(R, x, y, LOGO_DZ * s, X, Y, Z);
      k = 330.0f / (Z + 3.0f); bx[i] = ox + X * k; by[i] = oy + Y * k; bz[i] = Z;
    }
    for (int i = 0; i < L.count; i++) {
      int j = (i + 1) % L.count;
      add(bx[i], by[i], bx[j], by[j], bz[i] + bz[j], frontNear ? cFar : cNear);
      add(fx[i], fy[i], bx[i], by[i], fz[i] + bz[i], cSide);
      add(fx[i], fy[i], fx[j], fy[j], fz[i] + fz[j], frontNear ? cNear : cFar);
    }
  }
  for (int i = 1; i < nd; i++) {                   // insertion sort, larger Z (farther) first
    Seg sg = segs[first + i]; int16_t k = key[i]; int j = i - 1;
    while (j >= 0 && key[j] < k) { segs[first + j + 1] = segs[first + j]; key[j + 1] = key[j]; j--; }
    segs[first + j + 1] = sg; key[j + 1] = k;
  }
}

// ------------------------------------------------------------------ scene: plasma
static void IRAM_ATTR lyPlasma(float w) {
  int m = (int)(w * 215);
  float mt = tempo.mt;
  int t1 = (int)(mt * 37), t2 = (int)(mt * 23), t3 = (int)(mt * 51), t4 = (int)(mt * 44 + tempo.pulse * 50);
  int ca = (int)(cosf(mt * 0.21f) * 400), sa = (int)(sinf(mt * 0.21f) * 400);
  int8_t xs[LW];
  for (int x = 0; x < LW; x++) xs[x] = sinT[(x * 2 + t1) & 255];
  uint8_t* d = lo;
  const uint8_t* rp = radT;
  for (int y = 0; y < LH; y++) {
    int ys = sinT[(y * 3 + t2) & 255];
    int diag = y * sa + (t3 << 7);
    for (int x = 0; x < LW; x++) {
      int v = xs[x] + ys + sinT[((x * ca + diag) >> 7) & 255] + sinT[(*rp++ * 2 - t4) & 255];
      blendPx(d++, 128 + (v >> 2), m);
    }
  }
}

// ------------------------------------------------------------------ scene: tunnel
static void IRAM_ATTR lyTunnel(float w) {
  int m = (int)(w * 215);
  float mt = tempo.mt;
  int zo = (int)(mt * 70 + tempo.pulse * 28), ro = (int)(mt * 17);
  uint8_t* d = lo;
  for (int i = 0; i < LW * LH; i++) {
    int r = radT[i], dep = invT[r];
    int s1 = sinT[(angT[i] * 4 + ro + dep) & 255];
    int s2 = sinT[(dep * 2 + zo) & 255];
    int v = ((128 + ((s1 * s2) >> 7)) * shadeT[r]) >> 8;
    blendPx(d++, v, m);
  }
}

// ------------------------------------------------------------------ scene: metaballs
static void IRAM_ATTR lyBlobs(float w) {
  constexpr int NB = 5;
  static int32_t dx2[NB][LW], dy2[NB][LH];
  int m = (int)(w * 215);
  float mt = tempo.mt;
  for (int b = 0; b < NB; b++) {
    float bx = 80 + 62 * sinf(mt * (0.31f + 0.07f * b) + b * 1.7f);
    float by = 60 + 46 * sinf(mt * (0.43f - 0.05f * b) + b * 2.9f);
    for (int x = 0; x < LW; x++) { float e = x - bx; dx2[b][x] = (int32_t)(e * e); }
    for (int y = 0; y < LH; y++) { float e = y - by; dy2[b][y] = (int32_t)(e * e); }
  }
  int sc = (int)(256 * (1.0f - 0.45f * tempo.pulse));   // blobs swell on the beat
  uint8_t* d = lo;
  for (int y = 0; y < LH; y++) {
    for (int x = 0; x < LW; x++) {
      int v = 0;
      for (int b = 0; b < NB; b++) v += fallT[((dx2[b][x] + dy2[b][y]) * sc) >> 12];
      if (v > 255) v = 255;
      blendPx(d++, v, m);
    }
  }
}

// ------------------------------------------------------------------ scene: moire rings
static void IRAM_ATTR lyMoire(float w) {
  static int32_t ax2[LW], ay2[LH], bx2[LW], by2[LH];
  int m = (int)(w * 215);
  float mt = tempo.mt;
  float ax = 80 + 55 * sinf(mt * 0.37f), ay = 60 + 42 * cosf(mt * 0.29f);
  float bx = 80 + 55 * sinf(mt * 0.23f + 2), by = 60 + 42 * cosf(mt * 0.41f + 1);
  for (int x = 0; x < LW; x++) { ax2[x] = (int32_t)((x - ax) * (x - ax)); bx2[x] = (int32_t)((x - bx) * (x - bx)); }
  for (int y = 0; y < LH; y++) { ay2[y] = (int32_t)((y - ay) * (y - ay)); by2[y] = (int32_t)((y - by) * (y - by)); }
  int o1 = (int)(mt * 60 + tempo.pulse * 45), o2 = (int)(mt * 41);
  uint8_t* d = lo;
  for (int y = 0; y < LH; y++) {
    for (int x = 0; x < LW; x++) {
      int s1 = sinT[(sqrtT[(ax2[x] + ay2[y]) >> 4] * 3 - o1) & 255];
      int s2 = sinT[(sqrtT[(bx2[x] + by2[y]) >> 4] * 3 - o2) & 255];
      blendPx(d++, 128 + ((s1 * s2) >> 7), m);
    }
  }
}

// ------------------------------------------------------------------ scene: warp-speed starfield
constexpr int NSTAR = 130;
static struct Star { float x, y, z; } stars[NSTAR];
static float frand() { return (int32_t)(esp_random() & 0xFFFF) / 32768.0f - 1.0f; }   // -1..1
static void respawn(Star& s, bool anywhere) {
  s.x = frand(); s.y = frand() * 0.8f;
  s.z = anywhere ? 0.1f + 0.45f * (frand() + 1) : 1.0f;
}
static void lyStars(float w) {
  // Spin direction (left / none / right) is re-rolled every bar, or every breath in free-run.
  // The spin rides the pulse, so the field twists on the beat and coasts straight between beats.
  static int spinDir = 1;
  static float lastPhase = 0;
  bool reroll = tempo.locked ? (tempo.beat && (tempo.beatNo & 3) == 0) : (tempo.phase < lastPhase);
  lastPhase = tempo.phase;
  if (reroll) spinDir = (int)(esp_random() % 3) - 1;
  float ang = spinDir * 3.2f * tempo.pulse * dt;
  float ca = cosf(ang), sa = sinf(ang);

  float speed = 0.22f + 1.1f * tempo.pulse;
  float dz = speed * dt;
  for (Star& s : stars) {
    float px = 160 + s.x / s.z * 150, py = 120 + s.y / s.z * 150;   // where it was last frame
    float x = s.x * ca - s.y * sa, y = s.x * sa + s.y * ca;
    s.x = x; s.y = y;
    s.z -= dz;
    if (s.z < 0.05f) { respawn(s, false); continue; }
    float sx = 160 + s.x / s.z * 150, sy = 120 + s.y / s.z * 150;
    if (sx < -20 || sx > 340 || sy < -20 || sy > 260) { respawn(s, false); continue; }
    float b = 1.0f - s.z;
    line(px, py, sx, sy, (int)((150 + 105 * b) * w));
  }
}

// ------------------------------------------------------------------ scene: nested wireframe solids
static float icoV[12][3], octV[6][3] = {{1, 0, 0}, {-1, 0, 0}, {0, 1, 0}, {0, -1, 0}, {0, 0, 1}, {0, 0, -1}};
static uint8_t icoE[30][2], octE[12][2];
static void drawSolid(const float v[][3], int nv, const uint8_t e[][2], int ne, const Rot& R, float scale, float ox, float oy, float w) {
  float sx[12], sy[12], sz[12];
  for (int i = 0; i < nv; i++) {
    float X, Y, Z;
    xform(R, v[i][0], v[i][1], v[i][2], X, Y, Z);
    float k = scale * 3.2f / (Z * 0.45f + 3.2f);
    sx[i] = ox + X * k; sy[i] = oy + Y * k; sz[i] = Z;
  }
  for (int i = 0; i < ne; i++) {
    int a = e[i][0], b = e[i][1];
    float depth = (sz[a] + sz[b]) * 0.5f;              // -1 near .. +1 far
    line(sx[a], sy[a], sx[b], sy[b], (int)((215 - 40 * depth) * w));
  }
}
static void lyVector(float w) {
  float mt = tempo.mt, p = tempo.pulse;
  float ox = 160 + 50 * sinf(mt * 0.27f), oy = 120 + 30 * sinf(mt * 0.39f);
  float sc = (0.4f + 0.6f * w) * (1 + 0.28f * p);
  drawSolid(icoV, 12, icoE, 30, rotYPR(mt * 0.45f, mt * 0.31f, mt * 0.17f), 74 * sc, ox, oy, w);
  drawSolid(octV, 6, octE, 12, rotYPR(-mt * 0.9f, mt * 0.6f, 0), 30 * sc * (1 + 0.5f * p), ox, oy, w);
}

// ------------------------------------------------------------------ scene: 3D Lissajous ribbon
static void lyLissa(float w) {
  static const uint8_t AB[][3] = {{3, 2, 5}, {5, 4, 3}, {3, 4, 7}, {5, 6, 2}, {7, 4, 3}, {2, 5, 3}};
  float mt = tempo.mt, p = tempo.pulse;
  const uint8_t* f = AB[((int)(mt / 16)) % 6];
  float ph = mt * 0.35f, rx = 128 * (0.5f + 0.5f * w) * (1 + 0.12f * p), ry = 100 * (0.5f + 0.5f * w) * (1 + 0.12f * p);
  constexpr int N = 170;
  float px = 0, py = 0;
  for (int i = 0; i <= N; i++) {
    float s = i * (TAU / N);
    float x = 160 + rx * sinf(f[0] * s + ph), y = 120 + ry * sinf(f[1] * s);
    float z = sinf(f[2] * s + ph * 1.7f);
    if (i) line(px, py, x, y, (int)((205 + 50 * z) * w));
    px = x; py = y;
  }
}

// ------------------------------------------------------------------ scene: wireframe landscape flyover
// A scrolling height-field drawn as a perspective grid, with a flat valley down the middle and a
// wireframe sun on the horizon. The hills swell with the pulse.
static void lyGrid(float w) {
  constexpr int NX = 17, NZ = 11;                    // grid points across / into the distance
  constexpr float STEP_X = 2.0f, CAM_H = 1.5f, FOCAL = 112.0f, HORIZON = 96.0f, NEAR = 0.55f;
  static float px[NZ][NX], py[NZ][NX];
  static bool ok[NZ];
  static int cz[NZ];
  float mt = tempo.mt, p = tempo.pulse;
  float scroll = mt * 1.15f;
  int base = (int)scroll;
  float frac = scroll - base;
  float amp = 0.95f * (1.0f + 0.9f * p);
  for (int j = 0; j < NZ; j++) {
    float z = j + 1 - frac;
    ok[j] = z >= NEAR;
    if (!ok[j]) continue;
    float zabs = (float)(j + base);                  // hills travel with their row
    float k = FOCAL / z;
    float fade = 1.0f - z / (NZ + 0.5f);
    cz[j] = (int)(255 * w * (0.25f + 0.75f * fade));
    for (int i = 0; i < NX; i++) {
      float xw = (i - (NX - 1) * 0.5f) * STEP_X;
      float valley = fminf(1.0f, fabsf(xw) * 0.22f);
      float h = amp * valley * (0.6f + 0.6f * sinf(xw * 0.55f + zabs * 0.7f) * sinf(zabs * 0.45f + xw * 0.2f + 1.0f));
      px[j][i] = 160 + xw * k;
      py[j][i] = HORIZON + (CAM_H - h) * k;
    }
  }
  for (int j = 0; j < NZ; j++) {
    if (!ok[j]) continue;
    for (int i = 0; i < NX; i++) {
      if (i < NX - 1) line(px[j][i], py[j][i], px[j][i + 1], py[j][i + 1], cz[j]);
      if (j < NZ - 1) line(px[j][i], py[j][i], px[j + 1][i], py[j + 1][i], cz[j]);
    }
  }
  // sun: a ring sitting on the horizon, breathing with the pulse
  float r = 30 * (1 + 0.18f * p), sy = HORIZON - 26;
  constexpr int SEG = 24;
  for (int i = 0; i < SEG; i++) {
    float a0 = i * (TAU / SEG), a1 = (i + 1) * (TAU / SEG);
    line(160 + r * cosf(a0), sy + r * sinf(a0), 160 + r * cosf(a1), sy + r * sinf(a1), (int)(235 * w));
  }
  line(0, HORIZON + 4, 319, HORIZON + 4, (int)(120 * w));
}

// ------------------------------------------------------------------ scene: tesseract (4D hypercube)
static void lyTesseract(float w) {
  float mt = tempo.mt, p = tempo.pulse;
  float a = mt * 0.47f, b = mt * 0.31f, c = mt * 0.23f;
  float ca = cosf(a), sa = sinf(a), cb_ = cosf(b), sb = sinf(b), cc = cosf(c), sc = sinf(c);
  float ox = 160 + 46 * sinf(mt * 0.29f), oy = 120 + 26 * sinf(mt * 0.41f + 2);
  float scale = 66 * (0.4f + 0.6f * w) * (1 + 0.22f * p);
  float sx[16], sy[16], dep[16];
  for (int i = 0; i < 16; i++) {
    float x = (i & 1) ? 1 : -1, y = (i & 2) ? 1 : -1, z = (i & 4) ? 1 : -1, q = (i & 8) ? 1 : -1;
    float t1;
    t1 = x * ca - q * sa; q = x * sa + q * ca; x = t1;      // rotate in the X-W plane
    t1 = y * cb_ - z * sb; z = y * sb + z * cb_; y = t1;    // Y-Z plane
    t1 = z * cc - q * sc; q = z * sc + q * cc; z = t1;      // Z-W plane
    float k4 = 2.0f / (3.0f - q);                           // 4D -> 3D perspective
    x *= k4; y *= k4; z *= k4;
    float k3 = scale * 3.4f / (z + 3.4f);                   // 3D -> screen
    sx[i] = ox + x * k3; sy[i] = oy + y * k3;
    dep[i] = 0.5f * (z * 0.5f - q * 0.5f);                  // roughly -1 near .. +1 far
  }
  for (int i = 0; i < 16; i++)
    for (int bit = 1; bit < 16; bit <<= 1) {
      int j = i ^ bit;
      if (j < i) continue;                                  // each of the 32 edges once
      float d = (dep[i] + dep[j]) * 0.5f;
      line(sx[i], sy[i], sx[j], sy[j], (int)((210 - 45 * d) * w));
    }
}

// ------------------------------------------------------------------ scene: nova (beat-driven bursts)
// A shower of sparks leaves a random point on every beat (a bigger one from the centre on the
// downbeat). In free-run the bursts come about once a second.
constexpr float NOVA_TWINKLE = 0.8f;   // 0 = steady sparks, 1 = flicker all the way to dark
static void lyNova(float w) {
  constexpr int NP = 150;
  static struct Spark { float x, y, vx, vy, life; } sp[NP];
  static int head = 0;
  static float nextBurst = 0;
  bool burst = false, big = false;
  if (tempo.locked) { burst = tempo.beat; big = (tempo.beatNo & 3) == 0; }
  else if ((nextBurst -= dt) <= 0) { burst = true; nextBurst = 0.7f + 0.3f * (frand() + 1); big = (esp_random() & 3) == 0; }
  if (burst) {
    float bx = big ? 160 : 160 + 110 * frand(), by = big ? 115 : 115 + 70 * frand();
    int n = big ? 46 : 30;
    for (int i = 0; i < n; i++) {
      float a = (frand() + 1) * 3.14159f, v = (big ? 150.0f : 105.0f) * (0.35f + 0.65f * (frand() + 1) * 0.5f);
      sp[head] = {bx, by, cosf(a) * v, sinf(a) * v, 1.0f};
      head = (head + 1) % NP;
    }
  }
  float drag = expf(-1.5f * dt);
  for (Spark& s : sp) {
    if (s.life <= 0) continue;
    float x0 = s.x, y0 = s.y;
    s.vx *= drag; s.vy = s.vy * drag + 45 * dt;       // a little gravity
    s.x += s.vx * dt; s.y += s.vy * dt;
    s.life -= dt * 0.60f;
    if (s.life <= 0 || s.x < -10 || s.x > 330 || s.y < -10 || s.y > 250) { s.life = 0; continue; }
    // twinkle: brightness re-rolled every frame, with the odd full-white glint;
    // flicker deepens as the spark dies
    uint32_t r = esp_random();
    float tw = 1.0f - NOVA_TWINKLE * (1.0f - 0.5f * s.life) * ((r & 255) / 255.0f);
    int c = (r & 0x700) == 0 ? 255 : (int)((95 + 160 * s.life) * tw);
    line(x0, y0, s.x, s.y, (int)(c * w));
  }
}

// ------------------------------------------------------------------ scenes & palettes
struct Scene {
  const char* name;
  void (*draw)(float w);
  float zoom, zoomR, rot, swirl, ripple, decay, kick;   // feedback warp, per frame at 30 fps
};
static const Scene SCENES[] = {
  //  name      layer     zoom   zoomR   rot     swirl   ripple  decay  kick
  {"MAXX",     lyLogo,   0.950f, 0.000f, 0.010f, 0.000f, 0.0000f, 0.954f, 0.10f},
  {"PLASMA",   lyPlasma, 1.010f, 0.000f, 0.008f, 0.030f, 0.0030f, 0.96f, 0.03f},
  {"TUNNEL",   lyTunnel, 1.030f, 0.000f, 0.000f, 0.015f, 0.0000f, 0.95f, 0.05f},
  {"WARP",     lyStars,  0.955f,-0.020f, 0.000f, 0.000f, 0.0000f, 0.91f,-0.04f},   // zoom < 1: trails fall back toward the centre, behind the stars
  {"VECTOR",   lyVector, 1.040f, 0.000f, 0.026f, 0.000f, 0.0000f, 0.91f, 0.06f},
  {"LISSAJOUS",lyLissa,  0.970f, 0.000f, 0.036f, 0.020f, 0.0000f, 0.945f, 0.07f},
  {"BLOBS",    lyBlobs,  1.000f, 0.010f, 0.000f, 0.045f, 0.0040f, 0.95f, 0.03f},
  {"MOIRE",    lyMoire,  1.000f, 0.000f, 0.000f, 0.000f, 0.0030f, 0.95f, 0.03f},
  {"GRID",     lyGrid,   1.000f, 0.000f, 0.000f, 0.000f, 0.0000f, 0.80f, 0.02f},
  {"TESSERACT",lyTesseract,1.040f,0.000f,-0.022f, 0.000f, 0.0000f, 0.91f, 0.06f},
  {"NOVA",     lyNova,   1.004f, 0.000f, 0.004f, 0.000f, 0.0000f, 0.972f, 0.03f},
};
constexpr int NS = sizeof(SCENES) / sizeof(SCENES[0]);

// Palettes are built for a panel that ghosts: everything below index 40 is pure black (so fading trails
// vanish instead of smearing), then a steep ramp through three saturated colours to a hot tip.
// Colour stops sit at index 96 / 160 / 216 / 255.
constexpr int PAL_FLOOR = 40;
static const uint8_t PAL_STOPS[][4][3] = {
  {{90, 0, 200}, {255, 0, 140}, {255, 200, 0}, {255, 255, 255}},     // neon
  {{0, 40, 200}, {0, 170, 255}, {140, 255, 255}, {255, 255, 255}},   // ice
  {{0, 120, 40}, {60, 255, 0}, {240, 255, 0}, {255, 255, 255}},      // acid
  {{190, 0, 0}, {255, 90, 0}, {255, 220, 0}, {255, 255, 200}},       // fire
  {{120, 0, 220}, {255, 40, 180}, {0, 230, 255}, {255, 255, 255}},   // vapor
  {{0, 90, 110}, {0, 230, 200}, {255, 230, 0}, {255, 255, 255}},     // cyber
  {{0, 60, 255}, {255, 0, 200}, {255, 150, 60}, {255, 255, 255}},    // miami
  {{0, 90, 0}, {0, 200, 40}, {80, 255, 120}, {220, 255, 220}},       // phosphor
  {{60, 0, 160}, {150, 40, 255}, {255, 120, 255}, {255, 255, 255}},  // ultraviolet
  {{140, 0, 90}, {255, 60, 40}, {255, 180, 0}, {255, 255, 180}},     // sunset
};
constexpr int NPAL = sizeof(PAL_STOPS) / sizeof(PAL_STOPS[0]);
static uint8_t palTgt[256][3];      // the target palette, expanded from its stops only when it changes
static void palExpand(int p) {
  static const int POS[5] = {PAL_FLOOR, 96, 160, 216, 255};
  for (int i = 0; i < 256; i++) {
    int seg = 0;
    while (seg < 3 && i > POS[seg + 1]) seg++;
    for (int c = 0; c < 3; c++) {
      int lo_ = seg ? PAL_STOPS[p][seg - 1][c] : 0, hi_ = PAL_STOPS[p][seg][c];
      palTgt[i][c] = i <= PAL_FLOOR ? 0 : lo_ + (hi_ - lo_) * (i - POS[seg]) / (POS[seg + 1] - POS[seg]);
    }
  }
}
static float palCur[256][3];        // what is on screen right now; eases toward palTgt
static int palTarget = 0;
static float palSec = 0, palBeats = 0;

static void palNext() {
  int n;
  do { n = esp_random() % NPAL; } while (n == palTarget);
  palTarget = n;
  palExpand(n);
  palSec = 0; palBeats = 0;
}

// ------------------------------------------------------------------ director
static int cur = 0;                 // scene we are in / fading to
static float wgt[NS];               // linear fade position per scene
static float eff[NS];               // eased weight actually used
static float sceneSec = 0, sceneBeats = 0;
static uint32_t bag = 0;            // scenes already shown this cycle
static bool skipReq = false;

static void next() { skipReq = true; }
static const char* sceneName() { return SCENES[cur].name; }

static void pickNext();
static void gotoScene(int n) {
  if (n < 0 || n >= NS) return;
  cur = n;
  sceneSec = 0; sceneBeats = 0;
}

static void pickNext() {
  bag |= 1u << cur;
  if (bag == (1u << NS) - 1) bag = 1u << cur;      // everything shown: refill, but never repeat the current one
  int n;
  do { n = esp_random() % NS; } while (bag & (1u << n));
  cur = n;
  sceneSec = 0; sceneBeats = 0;
  palNext();
}

static void director() {
  sceneSec += dt;
  if (tempo.locked) sceneBeats += dt * tempo.bpm / 60.0f;
  bool due = tempo.locked ? (sceneBeats >= 31.5f && tempo.beat && (tempo.beatNo & 3) == 0)   // change on a downbeat
                          : sceneSec > 20.0f;
  if (tempo.locked && sceneSec > 40) due = true;
  if (due || skipReq) { pickNext(); skipReq = false; }
  // palettes drift on their own clock: every 8 beats, or every 7 seconds in free-run
  palSec += dt;
  if (tempo.locked) palBeats += dt * tempo.bpm / 60.0f;
  if (tempo.locked ? (palBeats >= 7.5f && tempo.beat && (tempo.beatNo & 3) == 0) || palSec > 12 : palSec > 7.0f) palNext();
  // fade: two beats when we have a tempo, a slow three seconds otherwise
  float rate = (tempo.locked ? tempo.bpm / 120.0f : 0.33f) * dt;
  for (int i = 0; i < NS; i++) {
    float tgt = (i == cur) ? 1.0f : 0.0f;
    float d = tgt - wgt[i];
    wgt[i] += d > rate ? rate : (d < -rate ? -rate : d);
    eff[i] = wgt[i] * wgt[i] * (3 - 2 * wgt[i]);
  }
}

// ------------------------------------------------------------------ feedback warp
static inline __attribute__((always_inline)) uint8_t samp(const uint8_t* s, int32_t u, int32_t v) {
  constexpr int32_t UMAX = ((LW - 1) << 16) - 1, VMAX = ((LH - 1) << 16) - 1;
  if (u < -65536 || v < -65536 || u > UMAX + 0x20000 || v > VMAX + 0x20000) return 0;   // off-screen is black
  if (u < 0) u = 0; else if (u > UMAX) u = UMAX;
  if (v < 0) v = 0; else if (v > VMAX) v = VMAX;
  const uint8_t* p = s + (v >> 16) * LW + (u >> 16);
  int fx = (u >> 8) & 255, fy = (v >> 8) & 255;
  int a = p[0] + (((p[1] - p[0]) * fx) >> 8);
  int b = p[LW] + (((p[LW + 1] - p[LW]) * fx) >> 8);
  return a + (((b - a) * fy) >> 8);
}

static void IRAM_ATTR warp(const uint8_t* s, uint8_t* d, const Scene& P) {
  static int32_t gu[GY + 1][GX + 1], gv[GY + 1][GX + 1];
  float k = dt * 30;                                   // frame-rate independent feedback
  if (k > 3) k = 3;
  int dec = (int)(powf(P.decay, k) * 256);
  float zc = P.zoom * (1 + P.kick * tempo.pulse);
  for (int j = 0; j <= GY; j++) {
    for (int i = 0; i <= GX; i++) {
      float nx = (i * CELL - 80) / 80.0f, ny = (j * CELL - 60) / 80.0f;
      float r = sqrtf(nx * nx + ny * ny);
      float z = powf(fmaxf(0.5f, zc + P.zoomR * r), k);
      float a = (P.rot + P.swirl * (1.0f - r)) * k;
      float c = cosf(a), sn = sinf(a);
      float sx = (nx * c - ny * sn) / z + P.ripple * k * sinf(ny * 7 + t * 1.3f);
      float sy = (nx * sn + ny * c) / z + P.ripple * k * cosf(nx * 7 + t * 1.1f);
      gu[j][i] = (int32_t)((sx * 80 + 80) * 65536);
      gv[j][i] = (int32_t)((sy * 80 + 60) * 65536);
    }
  }
  for (int cy = 0; cy < GY; cy++) {
    for (int cx = 0; cx < GX; cx++) {
      int32_t ul = gu[cy][cx], vl = gv[cy][cx], ur = gu[cy][cx + 1], vr = gv[cy][cx + 1];
      int32_t dul = (gu[cy + 1][cx] - ul) / CELL, dvl = (gv[cy + 1][cx] - vl) / CELL;
      int32_t dur = (gu[cy + 1][cx + 1] - ur) / CELL, dvr = (gv[cy + 1][cx + 1] - vr) / CELL;
      uint8_t* row = d + cy * CELL * LW + cx * CELL;
      for (int y = 0; y < CELL; y++) {
        int32_t u = ul, v = vl, du = (ur - ul) / CELL, dv = (vr - vl) / CELL;
        for (int x = 0; x < CELL; x++) {
          row[x] = (samp(s, u, v) * dec) >> 8;
          u += du; v += dv;
        }
        ul += dul; vl += dvl; ur += dur; vr += dvr;
        row += LW;
      }
    }
  }
}

// 160x120 -> 320x240 with linear smoothing
static void IRAM_ATTR upscale(const uint8_t* s) {
  for (int y = 0; y < LH; y++) {
    const uint8_t* a = s + y * LW;
    const uint8_t* b = (y < LH - 1) ? a + LW : a;
    uint8_t* o0 = cb + (2 * y) * VW;
    uint8_t* o1 = o0 + VW;
    for (int x = 0; x < LW - 1; x++) {
      int p00 = a[x], p01 = a[x + 1], p10 = b[x], p11 = b[x + 1];
      o0[0] = p00;
      o0[1] = (p00 + p01) >> 1;
      o1[0] = (p00 + p10) >> 1;
      o1[1] = (p00 + p01 + p10 + p11) >> 2;
      o0 += 2; o1 += 2;
    }
    o0[0] = o0[1] = a[LW - 1];
    o1[0] = o1[1] = (a[LW - 1] + b[LW - 1]) >> 1;
  }
}

// ------------------------------------------------------------------ LCD push task (core 0)
// Tear-free output without a TE pin, in two parts:
//  1. The frame is sent in the panel's own refresh order. The glass refreshes along its 320-pixel axis
//     (left to right as we hold it), so the landscape canvas is streamed column by column in portrait
//     addressing. Written row by row instead, the write front crosses the refresh diagonally.
//  2. The panel is asked where its refresh currently is (command 45h) and the write only starts when
//     the two fronts cannot meet: both sweep the panel in about 15.5 ms, so a safe head start holds.
// Two DMA buffers alternate: while one chunk is on the wire, the next is being converted.
static uint32_t scanWaitUs = 0, scanTimeouts = 0;
static bool vsync = true;                        // serial 'v' toggles it, to compare with and without

// Current refresh line, or -1 during vertical blanking / on a doubtful read.
// This panel returns the 10-bit line number one bit late; decoded empirically against its 59.5 Hz sweep.
static int scanLine() {
  uint32_t v = lcd.getPanel()->readCommand(0x45, 0, 3);
  int n = (int)(((v >> 8) & 1) << 8) | (int)(((v >> 16) & 0x7F) << 1);
  return n ? n : -1;
}

static void waitForSafeScan() {
  constexpr int SAFE_LO = 44, SAFE_HI = 296;       // refresh must be this far from the top edge
  int64_t t0 = esp_timer_get_time();
  for (;;) {
    int a = scanLine(), b = scanLine();
    if (a >= SAFE_LO && b >= a && b <= a + 12 && b <= SAFE_HI) break;   // two agreeing reads
    if (esp_timer_get_time() - t0 > 8000) { scanTimeouts++; break; }    // never stall the picture
    delayMicroseconds(150);
  }
  scanWaitUs += (uint32_t)(esp_timer_get_time() - t0);
}

static void IRAM_ATTR pushTask(void*) {
  for (;;) {
    xSemaphoreTake(goSem, portMAX_DELAY);
    int top = inset, cols = VH - 2 * inset;          // inset only changes while this task is idle
    if (vsync) waitForSafeScan();
    lcd.setRotation(0);                              // portrait addressing = refresh order
    lcd.startWrite();
    lcd.setAddrWindow(top, 0, cols, VW);
    int b = 0;
    for (int x = 0; x < VW; x += PUSH_ROWS) {
      uint16_t* o = dmaBuf[b];
      for (int r = 0; r < PUSH_ROWS; r++) {
        const uint8_t* p = cb + (VH - 1 - top) * VW + x + r;   // canvas column x+r, bottom to top
        for (int c = 0; c < cols; c++) { *o++ = lut[*p]; p -= VW; }
      }
      lcd.writePixelsDMA(dmaBuf[b], PUSH_ROWS * cols, false);
      b ^= 1;
    }
    lcd.endWrite();
    lcd.setRotation(1);                              // back to landscape for the HUD
    xSemaphoreGive(doneSem);
  }
}

// ------------------------------------------------------------------ init / frame
static bool init() {
  for (int i = 0; i < 256; i++) {
    sinT[i] = (int8_t)lroundf(127 * sinf(i * TAU / 256));
    invT[i] = (uint8_t)((int)(6000.0f / (i + 5)) & 255);
    shadeT[i] = i * 3 > 255 ? 255 : i * 3;
  }
  for (int k = 0; k < 2560; k++) {
    float d2 = k * 16.0f;
    float q = sqrtf(d2) * 1.35f;
    sqrtT[k] = q > 255 ? 255 : (uint8_t)q;
    float f = 1.0f / (1.0f + d2 / 220.0f);
    fallT[k] = (uint8_t)(255 * f * f);
  }
  palExpand(0);
  for (int i = 0; i < 256; i++)
    for (int c = 0; c < 3; c++) palCur[i][c] = palTgt[i][c];
  palTarget = 0;

  // icosahedron: (0, +-1, +-phi) and cyclic permutations, normalised; edges are the 30 shortest pairs
  const float PHI = 1.618034f, N = 1.0f / sqrtf(1 + PHI * PHI);
  int n = 0;
  for (int a = -1; a <= 1; a += 2)
    for (int b = -1; b <= 1; b += 2) {
      icoV[n][0] = 0; icoV[n][1] = a * N; icoV[n][2] = b * PHI * N; n++;
      icoV[n][0] = a * N; icoV[n][1] = b * PHI * N; icoV[n][2] = 0; n++;
      icoV[n][0] = a * PHI * N; icoV[n][1] = 0; icoV[n][2] = b * N; n++;
    }
  int ne = 0;
  for (int i = 0; i < 12; i++)
    for (int j = i + 1; j < 12; j++) {
      float dx = icoV[i][0] - icoV[j][0], dy = icoV[i][1] - icoV[j][1], dz = icoV[i][2] - icoV[j][2];
      if (dx * dx + dy * dy + dz * dz < 1.2f && ne < 30) { icoE[ne][0] = i; icoE[ne][1] = j; ne++; }
    }
  ne = 0;
  for (int i = 0; i < 6; i++)
    for (int j = i + 1; j < 6; j++)
      if ((i >> 1) != (j >> 1)) { octE[ne][0] = i; octE[ne][1] = j; ne++; }
  for (Star& s : stars) respawn(s, true);

  cb = (uint8_t*)calloc(VW * VH, 1);
  fbA = (uint8_t*)calloc(LW * LH, 1);
  fbB = (uint8_t*)calloc(LW * LH, 1);
  for (auto& b : dmaBuf) b = (uint16_t*)heap_caps_malloc(PUSH_ROWS * VH * 2, MALLOC_CAP_DMA);
  goSem = xSemaphoreCreateBinary();
  doneSem = xSemaphoreCreateBinary();
  if (!fbA || !fbB || !cb || !dmaBuf[0] || !dmaBuf[1] || !goSem || !doneSem) return false;
  xSemaphoreGive(doneSem);                           // nothing is being pushed yet
  xTaskCreatePinnedToCore(pushTask, "vpush", 4096, nullptr, 2, nullptr, 0);   // Arduino loop() lives on core 1
  for (int i = 0; i < NS; i++) wgt[i] = eff[i] = 0;
  cur = 0;                                           // always open with the MAXX logo
  return true;
}

static uint32_t usLo = 0, usWait = 0, usHi = 0;   // profiling accumulators (microseconds)

// Renders one frame and hands it to the push task. `lcdIdle` is called at the one moment per frame
// when nothing else is talking to the LCD, so the caller can draw its HUD there.
// ------------------------------------------------------------------ ambient colour (for the RGB LED)
// The approximate colour of the picture: 48 canvas samples through the current palette, reduced to a
// hue and a level, then smoothed. Only computed while ledOn; a few microseconds per frame.
static bool ledOn = false;
static float ledRGB[3] = {0, 0, 0};              // 0..1 per channel
static void ledSample() {
  float r = 0, g = 0, b = 0;
  for (int y = 20; y < VH; y += 40) {
    const uint8_t* row = cb + y * VW;
    for (int x = 20; x < VW; x += 40) { const float* c = palCur[row[x]]; r += c[0]; g += c[1]; b += c[2]; }
  }
  float peak = fmaxf(r, fmaxf(g, b)), tgt[3] = {0, 0, 0};
  if (peak > 48.0f) {                              // 48 samples: an average above 1/255
    // hue: squared ratios keep the LED from washing out toward white
    float k = 1.0f / peak; r *= k; g *= k; b *= k;
    // level: square root, so sparse line scenes on a black background still glow; lifts with the beat
    float lvl = sqrtf(peak / (48 * 255.0f)) * (0.6f + 0.7f * tempo.pulse);
    if (lvl > 1) lvl = 1;
    tgt[0] = r * r * lvl; tgt[1] = g * g * lvl; tgt[2] = b * b * lvl;
  }
  float e = 1.0f - expf(-dt * 12.0f);
  for (int i = 0; i < 3; i++) ledRGB[i] += (tgt[i] - ledRGB[i]) * e;
}

static void IRAM_ATTR frame(float frameDt, void (*lcdIdle)()) {
  int64_t ta = esp_timer_get_time();
  dt = frameDt;
  t += dt;
  director();

  // blend the warp parameters of every scene that is on screen
  Scene P = {nullptr, nullptr, 0, 0, 0, 0, 0, 0, 0};
  float sum = 0;
  for (int i = 0; i < NS; i++) {
    float e = eff[i];
    if (e <= 0) continue;
    const Scene& S = SCENES[i];
    P.zoom += e * S.zoom; P.zoomR += e * S.zoomR; P.rot += e * S.rot; P.swirl += e * S.swirl;
    P.ripple += e * S.ripple; P.decay += e * S.decay; P.kick += e * S.kick;
    sum += e;
  }
  if (sum < 0.001f) { P = SCENES[cur]; sum = 1; }
  else {
    float inv = 1 / sum;
    P.zoom *= inv; P.zoomR *= inv; P.rot *= inv; P.swirl *= inv; P.ripple *= inv; P.decay *= inv; P.kick *= inv;
  }

  warp(fbA, fbB, P);

  lo = fbB;
  nseg = 0;
  for (int i = 0; i < NS; i++)
    if (eff[i] > 0.01f) SCENES[i].draw(eff[i]);

  // the previous frame is still going out to the LCD; wait for it before touching the canvas
  int64_t tb = esp_timer_get_time();
  xSemaphoreTake(doneSem, portMAX_DELAY);
  int64_t tc = esp_timer_get_time();
  if (lcdIdle) lcdIdle();

  // palette: ease toward the target palette (about two beats, or two seconds), brighten on the beat
  float ease = 1.0f - expf(-dt * (tempo.locked ? tempo.bpm / 60.0f : 1.0f) * 1.6f);
  int gain = (int)(256 * (1.0f + 0.3f * tempo.pulse));
  const uint8_t (*tgt)[3] = palTgt;
  for (int i = 0; i < 256; i++) {
    float* c = palCur[i];
    c[0] += (tgt[i][0] - c[0]) * ease; c[1] += (tgt[i][1] - c[1]) * ease; c[2] += (tgt[i][2] - c[2]) * ease;
    int r = ((int)c[0] * gain) >> 8, g = ((int)c[1] * gain) >> 8, b = ((int)c[2] * gain) >> 8;
    if (r > 255) r = 255;
    if (g > 255) g = 255;
    if (b > 255) b = 255;
    uint16_t c565 = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
    lut[i] = (c565 >> 8) | (c565 << 8);              // LCD wants big-endian
  }

  upscale(fbB);
  for (int i = 0; i < nseg; i++) hiLine(segs[i].x0, segs[i].y0, segs[i].x1, segs[i].y1, segs[i].c);
  xSemaphoreGive(goSem);
  if (ledOn) ledSample();
  int64_t td = esp_timer_get_time();
  usLo += (uint32_t)(tb - ta); usWait += (uint32_t)(tc - tb); usHi += (uint32_t)(td - tc);

  uint8_t* tmp = fbA; fbA = fbB; fbB = tmp;
}

}  // namespace vj
