// Claude desk light: shows Claude Code session state sent by Mac hooks over the home LAN.
// POST /event {"session":"..","project":"..","state":"work|need|done|end","detail":".."}
// No internet access, no accounts, no tokens: it only listens on the LAN.
#include <Arduino.h>
#include <Arduino_GFX_Library.h>
#include <SPI.h>
#include <WiFi.h>
#include <WiFiManager.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <driver/dac.h>
#include <Update.h>
#include "fonts/F13.h"
#include "fonts/F17.h"
#include "fonts/F27.h"

#define FW_VERSION "0.4.2"

// ---- pins (ESP32-2432S028) ----
#define TFT_MOSI 13
#define TFT_MISO 12
#define TFT_SCK 14
#define TFT_CS 15
#define TFT_DC 2
#define TFT_BL 21
#define XPT_CLK 25
#define XPT_MOSI 32
#define XPT_MISO 39
#define XPT_CS 33
#define XPT_IRQ 36
#define LED_R 4
#define LED_G 16
#define LED_B 17
#define SPK_DAC 26
#define TOUCH_XA 0.0890f
#define TOUCH_XB (-8.6f)
#define TOUCH_YA 0.0673f
#define TOUCH_YB (-16.9f)

#define W 320
#define H 240
#define MASC_X 0
#define MASC_Y 24
#define MASC_W 140
#define MASC_H 136
#define CHIP_Y 162
#define CHIP_H 34
#define BTN_Y 200
#define BTN_H 36

#define MAX_SESS 6
#define STALE_MS (30UL * 60 * 1000)
#define PIN_MS 60000UL

static Arduino_DataBus *bus = new Arduino_ESP32SPI(TFT_DC, TFT_CS, TFT_SCK, TFT_MOSI, TFT_MISO, HSPI);
static Arduino_GFX *gfx = new Arduino_ILI9341(bus, GFX_NOT_DEFINED, 1, false);
static Arduino_Canvas *cv = nullptr;
static WebServer server(80);
static Preferences prefs;
static SPIClass touchSPI(VSPI);

static constexpr uint16_t rgb(uint32_t c) {
  return ((c >> 8) & 0xF800) | ((c >> 5) & 0x07E0) | ((c >> 3) & 0x001F);
}

enum St : uint8_t { S_IDLE = 0, S_WORK, S_NEED, S_DONE };
struct Pal { uint16_t bg, bar, body, dark, lite, acc; const char *title; };
static const Pal PAL[4] = {
  {rgb(0x101018), rgb(0x2C2C2C), rgb(0x7A7A86), rgb(0x444444), rgb(0xD1D1D1), rgb(0xB3B3B3), "Idle"},
  {rgb(0x0D130C), rgb(0x173404), rgb(0x5E8F2A), rgb(0x27500A), rgb(0xC0DD97), rgb(0x97C459), "Working"},
  {rgb(0x1A130A), rgb(0x633806), rgb(0xB06F1C), rgb(0x633806), rgb(0xFAEEDA), rgb(0xFAC775), "Needs you"},
  {rgb(0x09131F), rgb(0x0C447C), rgb(0x3A7FCC), rgb(0x0C447C), rgb(0xE6F1FB), rgb(0x85B7EB), "Done"},
};
static const uint16_t BLUSH = rgb(0xF0997B);

struct Sess {
  bool used;
  char id[48], project[32], detail[128];
  St st;
  uint32_t since, seen, doneTook;
};
static Sess ss[MAX_SESS];
static int focus = -1, pinned = -1;
static uint32_t pinnedAt = 0;
static bool muted = false;
static bool dirty = true;
static St shownSt = S_IDLE;
static uint32_t t = 0;
static volatile int soundWanted = -1;  // St to play, -1 = none

// ------------------------------------------------------------------ sessions
static int countUsed() { int n = 0; for (auto &s : ss) n += s.used; return n; }

static int findSess(const char *id, bool create) {
  for (int i = 0; i < MAX_SESS; i++) if (ss[i].used && !strcmp(ss[i].id, id)) return i;
  if (!create) return -1;
  int slot = -1;
  for (int i = 0; i < MAX_SESS; i++) if (!ss[i].used) { slot = i; break; }
  if (slot < 0) {  // full: drop the oldest non-waiting session
    uint32_t oldest = UINT32_MAX;
    for (int i = 0; i < MAX_SESS; i++)
      if (ss[i].st != S_NEED && ss[i].seen < oldest) { oldest = ss[i].seen; slot = i; }
    if (slot < 0) slot = 0;
  }
  memset(&ss[slot], 0, sizeof(Sess));
  ss[slot].used = true;
  strlcpy(ss[slot].id, id, sizeof(ss[slot].id));
  return slot;
}

static void pickFocus() {
  if (pinned >= 0 && (!ss[pinned].used || millis() - pinnedAt > PIN_MS)) pinned = -1;
  int best = -1, bestRank = -1; uint32_t bestT = 0;
  for (int i = 0; i < MAX_SESS; i++) {
    if (!ss[i].used) continue;
    int rank = ss[i].st == S_NEED ? 3 : ss[i].st == S_WORK ? 2 : 1;
    // waiting: oldest first; others: most recent first
    uint32_t key = ss[i].st == S_NEED ? UINT32_MAX - ss[i].since : ss[i].seen;
    if (rank > bestRank || (rank == bestRank && key > bestT)) { best = i; bestRank = rank; bestT = key; }
  }
  // a new "needs you" always beats a pinned chip
  if (pinned >= 0 && !(bestRank == 3 && ss[pinned].st != S_NEED)) best = pinned;
  if (best != focus) { focus = best; dirty = true; }
}

static void applyEvent(const char *id, const char *project, const char *state, const char *detail) {
  if (!strcmp(state, "end")) {
    int i = findSess(id, false);
    if (i >= 0) ss[i].used = false;
    dirty = true; pickFocus(); return;
  }
  St st = !strcmp(state, "need") ? S_NEED : !strcmp(state, "done") ? S_DONE : S_WORK;
  int i = findSess(id, true);
  Sess &s = ss[i];
  uint32_t now = millis();
  if (s.st != st) {
    if (st == S_DONE && s.st == S_WORK) s.doneTook = now - s.since;
    // new prompt (not just answering a question) -> work blip; needs you; done
    if (st == S_NEED || st == S_DONE || (st == S_WORK && s.st != S_NEED)) soundWanted = st;
    if (!(st == S_WORK && s.st == S_NEED)) s.since = now;  // after answering, keep the work timer running
    s.st = st;
    dirty = true;
  }
  s.seen = now;
  if (project && *project) strlcpy(s.project, project, sizeof(s.project));
  // a generic "needs your permission" notification must not hide the detailed "Allow Bash: ..." text
  bool keep = detail && st == S_NEED && !strncmp(s.detail, "Allow ", 6) && strncmp(detail, "Allow ", 6);
  if (detail && !keep) { if (strcmp(s.detail, detail)) dirty = true; strlcpy(s.detail, detail, sizeof(s.detail)); }
  pickFocus();
}

static void sweep() {
  uint32_t now = millis();
  for (int i = 0; i < MAX_SESS; i++)
    if (ss[i].used && ss[i].st != S_DONE && now - ss[i].seen > STALE_MS) { ss[i].used = false; dirty = true; }
  pickFocus();
}

// ------------------------------------------------------------------ sound
// Low-volume tones per state. Each note: frequency (Hz), length (ms). Soft attack and release, no clicks.
struct Note { int hz, ms; };
static const Note SND_WORK[] = {{523, 70}};                          // one soft low blip: Claude started
static const Note SND_NEED[] = {{659, 110}, {880, 110}, {0, 120}, {659, 110}, {880, 140}};  // rising, twice: needs you
static const Note SND_DONE[] = {{784, 110}, {659, 110}, {523, 220}};  // gentle falling chime: done
static void playNotes(const Note *n, int count, float amp) {
  if (muted) return;
  digitalWrite(TFT_BL, HIGH);
  for (int i = 0; i < count; i++) {
    uint32_t len = n[i].ms * 1000UL, start = micros(), el;
    while ((el = micros() - start) < len) {
      float env = min(1.0f, min(el / 10000.0f, (len - el) / 25000.0f));
      float v = n[i].hz ? amp * env * sinf(el * 1e-6f * n[i].hz * 6.2832f) : 0;
      dacWrite(SPK_DAC, 128 + (int)v);
      delayMicroseconds(60);
    }
  }
  dacWrite(SPK_DAC, 128);
  dacDisable(SPK_DAC);
}
static void playSound(St st) {
  if (st == S_WORK) playNotes(SND_WORK, 1, 35);   // quietest: happens often
  if (st == S_NEED) playNotes(SND_NEED, 5, 60);
  if (st == S_DONE) playNotes(SND_DONE, 3, 50);
}

// ------------------------------------------------------------------ touch (cyd-wall-panel/src/touch.cpp)
static uint16_t xpt(uint8_t cmd) {
  digitalWrite(XPT_CS, LOW);
  touchSPI.transfer(cmd);
  uint16_t v = touchSPI.transfer16(0) >> 3;
  digitalWrite(XPT_CS, HIGH);
  return v;
}
static bool touchRead(int &x, int &y) {
  if (digitalRead(XPT_IRQ) != LOW) return false;
  touchSPI.beginTransaction(SPISettings(2000000, MSBFIRST, SPI_MODE0));
  uint32_t sx = 0, sy = 0; int n = 0;
  for (int i = 0; i < 8; i++) {
    if (xpt(0xB1) < 100) continue;
    sx += xpt(0xD1); sy += xpt(0x91); n++;
  }
  xpt(0x90); xpt(0x80);
  touchSPI.endTransaction();
  if (n < 6) return false;
  x = constrain((int)(TOUCH_XA * (sy / n) + TOUCH_XB), 0, W - 1);
  y = constrain((int)(TOUCH_YA * (sx / n) + TOUCH_YB), 0, H - 1);
  return true;
}

// ------------------------------------------------------------------ drawing helpers (canvas)
static void thick(float x0, float y0, float x1, float y1, float w, uint16_t c) {
  float dx = x1 - x0, dy = y1 - y0, l = sqrtf(dx * dx + dy * dy);
  if (l < 0.5f) { cv->fillCircle(x0, y0, w / 2, c); return; }
  float nx = -dy / l * w / 2, ny = dx / l * w / 2;
  cv->fillTriangle(x0 + nx, y0 + ny, x0 - nx, y0 - ny, x1 + nx, y1 + ny, c);
  cv->fillTriangle(x0 - nx, y0 - ny, x1 + nx, y1 + ny, x1 - nx, y1 - ny, c);
  cv->fillCircle(x0, y0, w / 2, c);
  cv->fillCircle(x1, y1, w / 2, c);
}
// arc from a0 to a1 (radians, canvas angles: 0 = right, PI/2 = down)
static void arcLine(float cx, float cy, float r, float a0, float a1, float w, uint16_t c) {
  const int n = 10;
  float px = cx + r * cosf(a0), py = cy + r * sinf(a0);
  for (int i = 1; i <= n; i++) {
    float a = a0 + (a1 - a0) * i / n, x = cx + r * cosf(a), y = cy + r * sinf(a);
    thick(px, py, x, y, w, c); px = x; py = y;
  }
}

// ------------------------------------------------------------------ the owl (low-poly, approved 2026-12-17)
// Everything is flat triangles on the 140x136 canvas. Owl at (70,72), branch at y ~122.
struct V { float x, y; };
static const uint32_t BODY[4] = {0x7A7A86, 0x5E8F2A, 0xB06F1C, 0x3A7FCC};
static const uint32_t LITE[4] = {0xD1D1D1, 0xC0DD97, 0xFAEEDA, 0xE6F1FB};
static const uint32_t ACC[4]  = {0xB3B3B3, 0x97C459, 0xFAC775, 0x85B7EB};
static const uint32_t BG[4]   = {0x101018, 0x0D130C, 0x1A130A, 0x09131F};
static const uint16_t BEAK = rgb(0xEF9F27), BEAK2 = rgb(0xBA7517), EYEW = rgb(0xFAF6EC), PUPIL = rgb(0x1A1A1A);

// lighten (f > 1) or darken (f < 1) a 24-bit colour, return RGB565
static uint16_t sh(uint32_t c, float f) {
  int ch[3] = {(int)(c >> 16) & 255, (int)(c >> 8) & 255, (int)c & 255};
  for (int &v : ch) v = constrain((int)lroundf(f > 1 ? v + (255 - v) * (f - 1) : v * f), 0, 255);
  return ((ch[0] & 0xF8) << 8) | ((ch[1] & 0xFC) << 3) | (ch[2] >> 3);
}
static void tri(V a, V b, V c, uint16_t col) {
  cv->fillTriangle(lroundf(a.x), lroundf(a.y), lroundf(b.x), lroundf(b.y), lroundf(c.x), lroundf(c.y), col);
}
static void ngon(float cx, float cy, float r, int n, uint16_t col) {
  for (int i = 0; i < n; i++) {
    float a = (i + 0.5f) / n * 2 * PI, b = (i + 1.5f) / n * 2 * PI;
    tri({cx, cy}, {cx + r * cosf(a), cy + r * sinf(a)}, {cx + r * cosf(b), cy + r * sinf(b)}, col);
  }
}
template <class F> static void fan(V c, const V *p, int n, uint32_t base, const float *fs, int nf, F T) {
  for (int i = 0; i < n; i++) tri(T(c), T(p[i]), T(p[(i + 1) % n]), sh(base, fs[i % nf]));
}

// The library clips text only at the right/bottom edge: a glyph above or left of the canvas writes
// outside its buffer and corrupts the heap (crash loop in v0.4.0). All canvas text goes through here.
static void cvText(float x, float y, const char *str, uint16_t col) {
  int16_t bx, by; uint16_t bw, bh;
  cv->getTextBounds(str, (int16_t)x, (int16_t)y, &bx, &by, &bw, &bh);
  if (bx < 0 || by < 0 || bx + bw > MASC_W || by + bh > MASC_H) return;
  cv->setTextColor(col); cv->setCursor((int16_t)x, (int16_t)y); cv->print(str);
}

enum Act : uint8_t { A_NONE, A_LOOK, A_STRETCH, A_YAWN, A_PREEN, A_SLEEP, A_COFFEE };
static Act act = A_NONE;
static int actT = 0, actLen = 0, spinT = 0, tickleT = 0, blinkT = 0;
static float lookX = 0;
struct Part { uint8_t k; float x, y, vx, vy, g; int16_t l; uint16_t c; uint8_t txt; };
static Part parts[40];
static const char *GLYPH[5] = {"{ }", "</>", "01", ";", "()"};
static void addPart(Part p) {
  for (auto &q : parts) if (q.l <= 0) { q = p; return; }
}
static float frnd(float a, float b) { return a + (b - a) * (random(1000) / 1000.0f); }
static void startConfetti() {
  static const uint16_t cc[4] = {rgb(0xFAC775), rgb(0x97C459), rgb(0x85B7EB), rgb(0xF0997B)};
  for (int i = 0; i < 24; i++) addPart({0, 70, 66, frnd(-3, 3), frnd(-8, -2), 0.25f, 40, cc[i % 4], 0});
}
static void feathers(float x, float y, int n) {
  for (int i = 0; i < n; i++) addPart({1, x, y, frnd(-2, 2), frnd(-3, 0), 0.07f, 50, 0, 0});
}
static bool longJob() {
  return focus >= 0 && ss[focus].st == S_WORK && millis() - ss[focus].since > 15UL * 60 * 1000;
}

static struct { float x[14], y[14], ph[14]; bool ok = false; } sky;

static void drawScene(St s, uint32_t bg, uint32_t lite) {
  cv->fillTriangle(0, 0, 140, 0, 0, 136, sh(bg, 1.08));
  cv->fillTriangle(140, 0, 140, 136, 0, 136, sh(bg, 1.0));
  if (!sky.ok) { for (int i = 0; i < 14; i++) { sky.x[i] = frnd(2, 138); sky.y[i] = frnd(2, 62); sky.ph[i] = frnd(0, 6); } sky.ok = true; }
  if (s == S_IDLE || s == S_DONE)
    for (int i = 0; i < 14; i++) {
      float tw = (sinf(t / 8.0f + sky.ph[i]) + 1) / 2;
      ngon(sky.x[i], sky.y[i], 1.0f + tw * 1.3f, 4, sh(lite, 0.35f + tw * 0.65f));
    }
  if (s == S_IDLE) { ngon(118, 18, 9, 8, rgb(0xE8E4D8)); ngon(122, 15, 8, 8, sh(bg, 1.08)); }
  tri({0, 136}, {0, 94}, {38, 108}, sh(bg, 1.5));   tri({38, 108}, {0, 136}, {70, 136}, sh(bg, 1.3));
  tri({38, 108}, {70, 136}, {86, 100}, sh(bg, 1.45)); tri({86, 100}, {70, 136}, {140, 136}, sh(bg, 1.25));
  tri({86, 100}, {140, 136}, {140, 90}, sh(bg, 1.4));
  tri({10, 122}, {132, 116}, {132, 124}, rgb(0x5A3B22)); tri({10, 122}, {132, 124}, {16, 128}, rgb(0x46301C));
  tri({104, 117}, {124, 104}, {112, 118}, rgb(0x5A3B22)); ngon(124, 103, 4, 5, rgb(0x3B6D11));
}

static void drawMascot(St s) {
  const uint32_t B = BODY[s], L = LITE[s], A = ACC[s], BGc = BG[s];
  const uint16_t acc = sh(A, 1), lite = sh(L, 1);
  bool lj = longJob();
  drawScene(s, BGc, L);

  // pick a random mood
  if (actT > 0 && --actT == 0) act = A_NONE;
  if (s != S_IDLE && act != A_COFFEE) act = A_NONE;
  if (s == S_IDLE && act == A_NONE && t % 80 == 0) { act = (Act)random(A_LOOK, A_SLEEP + 1); actT = actLen = 60; }
  if (lj && act == A_NONE && t % 140 == 70) { act = A_COFFEE; actT = actLen = 70; }
  if (!lj && act == A_COFFEE) act = A_NONE;
  float ph = actLen ? (float)(actLen - actT) / actLen : 0;   // 0..1 through the mood

  float ox = 70, oy = 72, bob = 0, wing = 0.15f, tilt = 0, hop = 0, turn = 0, beakOpen = 0, sway = 0;
  if (s == S_IDLE) {
    bob = sinf(t / 20.0f) * 1.5f; tilt = 0.1f + sinf(t / 40.0f) * 0.04f; wing = 0.1f;
    if (act == A_LOOK) { turn = sinf(ph * 2 * PI) * 0.8f; tilt = 0; }
    if (act == A_STRETCH) { wing = sinf(ph * PI) * 1.6f; bob = -sinf(ph * PI) * 4; }
    if (act == A_YAWN) { beakOpen = sinf(ph * PI) * 6; tilt = -0.15f; }
    if (act == A_PREEN) { tilt = 0.5f; turn = 0.5f; wing = 0.4f + sinf(t) * 0.1f; }
  }
  if (s == S_WORK) {
    bob = -fabsf(sinf(t / 4.0f)) * 2; tilt = sinf(t / 30.0f) * 0.12f + (lj ? 0.08f : 0);
    wing = 0.35f + sinf(t * 1.2f) * 0.12f;
    if (t % 14 == 0 && act != A_COFFEE) addPart({2, 70 + frnd(-15, 15), 94, 0, -1, 0, 30, 0, (uint8_t)random(5)});
  }
  if (s == S_NEED) {
    hop = -fabsf(sinf(t / 5.0f)) * 8; wing = 0.6f + fabsf(sinf(t / 2.5f)) * 0.9f; tilt = sinf(t / 6.0f) * 0.1f;
    if (t % 10 == 0) feathers(70 + (random(2) ? 32 : -32), 72, 1);
  }
  if (s == S_DONE) {
    int d = t % 100;
    hop = -fabsf(sinf(t / 6.0f)) * 10; wing = 1.3f + sinf(t / 3.0f) * 0.4f;
    sway = d < 50 ? sinf(t / 5.0f) * 6 : 0; tilt = sinf(t / 8.0f) * 0.15f;
    if (d == 50 && spinT <= 0) spinT = 40;
    if (t % 50 == 0) startConfetti();
  }
  if (tickleT > 0) { tickleT--; sway = sinf(tickleT) * 4; wing = 0.5f + fabsf(sinf(tickleT / 2.0f)) * 0.6f; }
  ox += sway; oy += bob + hop;

  if (s == S_NEED) { int a = t % 30; if (a < 24) cv->drawCircle(70, 66, 46 + a, acc); }
  cv->fillRoundRect(42 - hop * 0.8f, 112, 56 + hop * 1.6f, 6, 3, sh(BGc, 0.5));

  const float k = 0.85f;
  auto T = [&](V q) { return V{ox + q.x * k, oy + q.y * k}; };
  for (int sd = -1; sd <= 1; sd += 2) {
    float a = -sd * wing, ca = cosf(a), sa = sinf(a);
    auto WG = [&](V q) { float x = q.x * sd * k, y = q.y * k; return V{ox + sd * 24 + x * ca - y * sa, oy - 3 + x * sa + y * ca}; };
    tri(WG({0, 0}), WG({10, 6}), WG({2, 40}), sh(B, 0.7f));
    tri(WG({0, 0}), WG({2, 40}), WG({-6, 30}), sh(B, 0.55f));
    tri(WG({2, 40}), WG({10, 6}), WG({8, 30}), sh(B, 0.62f));
  }
  static const V body[9] = {{-20, -8}, {-32, 8}, {-30, 30}, {-18, 44}, {0, 48}, {18, 44}, {30, 30}, {32, 8}, {20, -8}};
  static const float bodyF[9] = {0.85f, 1, 0.75f, 0.95f, 0.8f, 1.05f, 0.9f, 0.78f, 1};
  fan({0, 18}, body, 9, B, bodyF, 9, T);
  static const V belly[6] = {{-14, 2}, {-19, 24}, {0, 40}, {19, 24}, {14, 2}, {0, -4}};
  static const float bellyF[6] = {0.9f, 1, 0.82f, 0.95f, 0.88f, 1};
  fan({0, 20}, belly, 6, L, bellyF, 6, T);
  for (int i = 0; i < 3; i++)
    for (int j = -1; j <= 1; j += 2) { float x = j * 7, y = 10 + i * 9; tri(T({x - 4, y}), T({x + 4, y}), T({x, y + 4}), sh(B, 0.8f)); }
  if (s == S_WORK && act != A_COFFEE) {
    tri(T({-26, 22}), T({26, 22}), T({22, 40}), rgb(0x3A3A3A));
    tri(T({-26, 22}), T({22, 40}), T({-22, 40}), rgb(0x2C2C2C));
    tri(T({-20, 24}), T({20, 24}), T({0, 36}), acc);
  }
  if (act == A_COFFEE) {
    V m = T({22, 10 - sinf(ph * PI) * 22});
    cv->fillRect(m.x - 6, m.y - 7, 12, 13, rgb(0xE8E4D8));
    cv->fillRect(m.x - 5, m.y - 6, 10, 3, rgb(0x6B3F1D));
    if (t % 8 < 4) cv->fillRect(m.x - 2, m.y - 14, 2, 4, lite);
  }
  tri(T({-16, 48}), T({-4, 48}), T({-10, 42}), BEAK);
  tri(T({4, 48}), T({16, 48}), T({10, 42}), BEAK);

  // head: tilt, partial turn, full spin (squash in x; back of the head shows no face)
  float sp = cosf(turn); bool back = false;
  if (spinT > 0) { spinT--; float a = (40 - spinT) / 40.0f * 2 * PI; sp = cosf(a); back = sp < 0; }
  float ct = cosf(tilt), st = sinf(tilt), asp = fabsf(sp), shiftX = sinf(turn) * 6;
  auto HD = [&](V q) { float x = q.x * asp * k + shiftX, y = (q.y + 8) * k; return V{ox + x * ct - y * st, oy - 7 + x * st + y * ct}; };
  static const V head[8] = {{-30, -22}, {-26, -40}, {-12, -48}, {12, -48}, {26, -40}, {30, -22}, {20, -8}, {-20, -8}};
  static const float headF[8] = {1.1f, 0.9f, 1.15f, 0.95f, 1.05f, 0.85f, 1, 0.92f};
  fan({0, -26}, head, 8, B, headF, 8, HD);
  tri(HD({-26, -40}), HD({-32, -60}), HD({-12, -48}), sh(B, 0.8f));
  tri(HD({26, -40}), HD({32, -60}), HD({12, -48}), sh(B, 0.72f));
  if (!back) {
    static const V disc[10] = {{-26, -26}, {-20, -38}, {-4, -36}, {0, -30}, {4, -36}, {20, -38}, {26, -26}, {16, -14}, {0, -18}, {-16, -14}};
    static const float discF[4] = {1.25f, 1.35f, 1.2f, 1.3f};
    fan({0, -26}, disc, 10, B, discF, 4, HD);
    if (--blinkT < 0 && random(100) < 2) blinkT = 6;
    bool closed = (s == S_IDLE && (act == A_NONE || act == A_SLEEP || act == A_PREEN)) || (blinkT > 0 && blinkT < 4) ||
                  (act == A_COFFEE && actT < 40 && actT > 20);
    bool happy = s == S_DONE || spinT > 0 || tickleT > 0;
    if (s == S_WORK && t % 50 == 0) lookX = frnd(-2, 2);
    uint16_t dark = sh(B, 0.35f);
    for (int ex = -12; ex <= 12; ex += 24) {
      V e = HD({(float)ex, -26});
      if (happy) { V a = HD({ex - 8.f, -24}), b = HD({(float)ex, -31}), c = HD({ex + 8.f, -24}); thick(a.x, a.y, b.x, b.y, 3, dark); thick(b.x, b.y, c.x, c.y, 3, dark); }
      else if (closed) { V a = HD({ex - 8.f, -25}), b = HD({ex + 8.f, -25}); thick(a.x, a.y, b.x, b.y, 3, dark); }
      else {
        float r = s == S_NEED ? 12 : 9, px = s == S_WORK ? lookX : act == A_LOOK ? sinf(turn) * 4 : 0, py = s == S_WORK ? 3 : 0;
        ngon(e.x, e.y, r, 8, EYEW); ngon(e.x, e.y, r - 3, 8, acc);
        ngon(e.x + px, e.y + py, s == S_NEED ? 3.5f : 4.5f, 6, PUPIL);
        cv->fillRect(e.x + px - 3, e.y + py - 4, 2, 2, rgb(0xFFFFFF));
        if (lj) {  // heavy lids on a long job
          tri(HD({ex - 10.f, -36}), HD({ex + 10.f, -36}), HD({ex + 10.f, -27}), sh(B, 1.2f));
          tri(HD({ex - 10.f, -36}), HD({ex + 10.f, -27}), HD({ex - 10.f, -27}), sh(B, 1.1f));
        }
      }
    }
    tri(HD({-5, -20}), HD({5, -20}), HD({0, -9 - beakOpen}), BEAK);
    tri(HD({-5, -20}), HD({0, -20}), HD({0, -9 - beakOpen}), BEAK2);
    if (beakOpen > 1) tri(HD({-4, -18 + beakOpen}), HD({4, -18 + beakOpen}), HD({0, -12 + beakOpen}), rgb(0xC9762A));
  }
  if (lj && act != A_COFFEE && t % 60 < 30) { V d = HD({26, -36 + (t % 60) / 3.0f}); ngon(d.x, d.y, 2.5f, 6, rgb(0x85B7EB)); }
  cv->setFont(&F13);
  if (s == S_IDLE && (act == A_NONE || act == A_SLEEP)) {
    float z = fmodf(t / 15.0f, 3);
    cvText(ox + 28 + z * 6, oy - 52 - z * 8, "z", acc);
    cvText(ox + 40, oy - 70, "z", acc);
  }
  if (s == S_NEED) {
    float sy = max(2.0f, oy - 82);
    tri({ox + 34, sy}, {ox + 56, sy}, {ox + 52, sy + 24}, acc);
    tri({ox + 34, sy}, {ox + 52, sy + 24}, {ox + 38, sy + 24}, acc);
    cv->setFont(&F17); cvText(ox + 41, sy + 19, "!", rgb(0x412402));
    cv->setFont(&F13);
  }
  if (spinT > 0 && spinT < 20) { cvText(ox + 26, max(14.0f, oy - 62), "hoo!", lite); }
  if (tickleT > 0) { cvText(ox + 26, max(14.0f, oy - 62), "hehe", lite); }

  for (auto &o : parts) {
    if (o.l <= 0) continue;
    o.l--; o.x += o.vx; o.y += o.vy; o.vy += o.g;
    if (o.k == 0) tri({o.x, o.y}, {o.x + 5, o.y + 1}, {o.x + 2, o.y + 5}, o.c);
    else if (o.k == 1) { float a = sinf(o.l / 4.0f); tri({o.x, o.y}, {o.x + 7 * cosf(a), o.y + 3}, {o.x + 2, o.y + 5}, sh(B, 1.2f)); }
    else if (o.l > 8 || t % 2) { cvText(o.x, o.y, GLYPH[o.txt], acc); }
  }
  cv->flush();
}

// ------------------------------------------------------------------ static parts of the screen
static void fmtDur(uint32_t ms, char *out, size_t n) {
  uint32_t s = ms / 1000;
  if (s >= 3600) snprintf(out, n, "%luh %02lum", s / 3600, (s / 60) % 60);
  else snprintf(out, n, "%lum %02lus", s / 60, s % 60);
}

static void textFit(const GFXfont *f, const char *s, int x, int y, int maxW, uint16_t c) {
  char buf[64]; strlcpy(buf, s, sizeof(buf));
  gfx->setFont(f);
  int16_t bx, by; uint16_t bw, bh;
  int len = strlen(buf);
  while (len > 0) {
    gfx->getTextBounds(buf, 0, 0, &bx, &by, &bw, &bh);
    if (bw <= maxW) break;
    buf[--len] = 0;
    if (len > 2) { buf[len - 1] = '.'; buf[len - 2] = '.'; }
  }
  gfx->setTextColor(c); gfx->setCursor(x, y); gfx->print(buf);
}

// Word-wrap s into up to `lines` lines of width maxW starting at baseline y (16 px apart).
static void textWrap(const char *s, int x, int y, int maxW, int lines, uint16_t c) {
  gfx->setFont(&F13); gfx->setTextColor(c);
  const char *p = s;
  for (int ln = 0; ln < lines && *p; ln++) {
    while (*p == ' ') p++;
    char buf[64]; int best = 0, len = 0;
    int16_t bx, by; uint16_t bw, bh;
    while (p[len] && len < 63) {
      memcpy(buf, p, len + 1); buf[len + 1] = 0;
      gfx->getTextBounds(buf, 0, 0, &bx, &by, &bw, &bh);
      if (bw > maxW) break;
      len++;
      if (p[len] == ' ' || p[len] == 0) best = len;
    }
    if (!best || (p[len] && ln == lines - 1)) best = len;  // no space to break at, or last line
    if (ln == lines - 1 && p[best]) { textFit(&F13, p, x, y + ln * 16, maxW, c); return; }
    memcpy(buf, p, best); buf[best] = 0;
    gfx->setCursor(x, y + ln * 16); gfx->print(buf);
    p += best;
  }
}

static St curSt() { return focus >= 0 ? ss[focus].st : S_IDLE; }

static void drawThirdLine() {
  const Pal &p = PAL[curSt()];
  gfx->fillRect(MASC_W, 141, W - MASC_W, 20, p.bg);
  char line[48] = "";
  if (focus >= 0) {
    Sess &s = ss[focus];
    int waiting = 0;
    for (auto &o : ss) waiting += o.used && o.st == S_NEED;
    char d[20];
    if (s.st == S_WORK) { fmtDur(millis() - s.since, d, sizeof(d)); snprintf(line, sizeof(line), "%s elapsed", d); }
    else if (s.st == S_NEED) snprintf(line, sizeof(line), waiting > 1 ? "+%d more waiting" : (muted ? "muted" : "beep!"), waiting - 1);
    else if (s.st == S_DONE && s.doneTook) { fmtDur(s.doneTook, d, sizeof(d)); snprintf(line, sizeof(line), "took %s", d); }
  } else {
    snprintf(line, sizeof(line), "%s", WiFi.localIP().toString().c_str());
  }
  textFit(&F13, line, MASC_W + 6, 155, W - MASC_W - 10, p.acc);
}

static void drawButtons(const Pal &p) {
  const char *lbl[2] = {muted ? "Unmute" : "Mute", "Clear"};
  for (int i = 0; i < 2; i++) {
    int x = 8 + i * 156;
    gfx->fillRect(x, BTN_Y, 148, BTN_H, p.bg);
    gfx->drawRoundRect(x, BTN_Y, 148, BTN_H, 6, (i == 0 && muted) ? p.acc : p.dark);
    if (i == 0 && muted) gfx->drawRoundRect(x + 1, BTN_Y + 1, 146, BTN_H - 2, 5, p.acc);
    gfx->setFont(&F13);
    int16_t bx, by; uint16_t bw, bh;
    gfx->getTextBounds(lbl[i], 0, 0, &bx, &by, &bw, &bh);
    gfx->setTextColor(p.lite); gfx->setCursor(x + 74 - bw / 2, BTN_Y + 23); gfx->print(lbl[i]);
  }
}

static int chipList[4], chipCount = 0;

static void drawChips(const Pal &p) {
  gfx->fillRect(0, CHIP_Y, W, CHIP_H, p.bg);
  chipCount = 0;
  if (countUsed() < 2) return;
  for (int i = 0; i < MAX_SESS && chipCount < 4; i++) if (ss[i].used) chipList[chipCount++] = i;
  int cw = (W - 16 - 4 * 3) / 4;
  for (int k = 0; k < chipCount; k++) {
    Sess &s = ss[chipList[k]];
    const Pal &q = PAL[s.st];
    int x = 8 + k * (cw + 4);
    gfx->fillRoundRect(x, CHIP_Y, cw, CHIP_H, 5, q.bar);
    if (chipList[k] == focus) gfx->drawRoundRect(x, CHIP_Y, cw, CHIP_H, 5, q.acc);
    textFit(&F13, s.project[0] ? s.project : "session", x + 4, CHIP_Y + 14, cw - 8, q.lite);
    char st[16];
    if (s.st == S_WORK) { uint32_t m = (millis() - s.since) / 60000; snprintf(st, sizeof(st), "work %lum", m); }
    else strcpy(st, s.st == S_NEED ? "need" : "done");
    textFit(&F13, st, x + 4, CHIP_Y + 29, cw - 8, q.acc);
  }
}

static void drawStatic() {
  St s = curSt();
  const Pal &p = PAL[s];
  gfx->fillRect(MASC_W, MASC_Y, W - MASC_W, CHIP_Y - MASC_Y, p.bg);
  gfx->fillRect(0, 0, W, 24, p.bar);
  const char *proj = focus >= 0 && ss[focus].project[0] ? ss[focus].project : "Claude desk light";
  textFit(&F13, proj, 8, 17, 200, p.lite);
  char right[24];
  int n = countUsed();
  if (n > 1) snprintf(right, sizeof(right), "%s%d sessions", muted ? "mute  " : "", n);
  else snprintf(right, sizeof(right), "%s", muted ? "mute" : "");
  gfx->setFont(&F13);
  int16_t bx, by; uint16_t bw, bh;
  gfx->getTextBounds(right, 0, 0, &bx, &by, &bw, &bh);
  gfx->setTextColor(p.acc); gfx->setCursor(W - 8 - bw, 17); gfx->print(right);

  textFit(&F27, p.title, MASC_W + 6, 70, W - MASC_W - 10, p.acc);
  const char *detail = focus >= 0 ? ss[focus].detail : "Waiting for Claude";
  if (s == S_DONE && !detail[0]) detail = "Your turn";
  textWrap(detail, MASC_W + 6, 96, W - MASC_W - 10, 3, p.lite);
  drawThirdLine();
  drawChips(p);
  drawButtons(p);
  if (s == S_DONE && shownSt != S_DONE) startConfetti();
  shownSt = s;
  // RGB LED: dim glow in the state colour (active low)
  uint8_t lr = s == S_NEED ? 40 : 0, lg = s == S_WORK ? 25 : s == S_NEED ? 15 : 0, lb = s == S_DONE ? 40 : 0;
  ledcWrite(1, 255 - lr); ledcWrite(2, 255 - lg); ledcWrite(3, 255 - lb);
}

static void message(const char *a, const char *b) {
  gfx->fillScreen(PAL[0].bg);
  textFit(&F17, a, 12, 100, 296, PAL[0].lite);
  textFit(&F13, b, 12, 130, 296, PAL[0].acc);
}

// ------------------------------------------------------------------ touch handling
static void onTap(int x, int y) {
  if (y >= BTN_Y - 4) {
    if (x < W / 2) {
      muted = !muted; prefs.putBool("muted", muted);
    } else {
      for (auto &s : ss) if (s.used && s.st == S_DONE) s.used = false;
      pinned = -1; pickFocus();
    }
    dirty = true;
  } else if (y >= CHIP_Y && y < CHIP_Y + CHIP_H && chipCount) {
    int cw = (W - 16 - 12) / 4, k = (x - 8) / (cw + 4);
    if (k >= 0 && k < chipCount) {
      int i = chipList[k];
      if (pinned == i && ss[i].st == S_DONE) { ss[i].used = false; pinned = -1; }
      else { pinned = i; pinnedAt = millis(); }
      pickFocus(); dirty = true;
    }
  } else if (x < MASC_W && y > MASC_Y && y < CHIP_Y) {
    if (y < MASC_Y + 68) { if (spinT <= 0) spinT = 40; }
    else { tickleT = 30; feathers(70, 86, 8); }
  }
}

static void pollTouch() {
  static bool down = false;
  static uint32_t lastSeen = 0, downAt = 0, lastSample = 0;
  static int lx, ly;
  uint32_t now = millis();
  if (now - lastSample < 20) return;
  lastSample = now;
  int x, y;
  if (touchRead(x, y)) {
    lastSeen = now; lx = x; ly = y;
    if (!down) { down = true; downAt = now; }
    if (now - downAt > 10000) {  // hold 10 s: forget WiFi and restart setup
      message("Forgetting WiFi...", "Restarting into setup mode");
      WiFiManager wm; wm.resetSettings(); delay(1000); ESP.restart();
    }
  } else if (down && now - lastSeen > 80) {
    down = false;
    onTap(lx, ly);
  }
}

// ------------------------------------------------------------------ web
static void handleEvent() {
  JsonDocument d;
  if (deserializeJson(d, server.arg("plain"))) { server.send(400, "text/plain", "bad json\n"); return; }
  const char *id = d["session"] | "default";
  applyEvent(id, d["project"] | "", d["state"] | "work", d["detail"] | (const char *)nullptr);
  server.send(200, "text/plain", "ok\n");
}

static void handleState() {
  JsonDocument d;
  d["version"] = FW_VERSION; d["muted"] = muted; d["heap"] = ESP.getFreeHeap();
  static const char *rr[] = {"unknown", "power-on", "external", "software", "panic", "int-watchdog", "task-watchdog", "watchdog", "deep-sleep", "brownout", "sdio"};
  int r = (int)esp_reset_reason(); d["reset"] = r >= 0 && r <= 10 ? rr[r] : "?";
  d["uptime"] = millis() / 1000; d["rssi"] = WiFi.RSSI();
  JsonArray a = d["sessions"].to<JsonArray>();
  static const char *nm[4] = {"idle", "work", "need", "done"};
  for (auto &s : ss) if (s.used) {
    JsonObject o = a.add<JsonObject>();
    o["project"] = s.project; o["state"] = nm[s.st]; o["detail"] = s.detail;
  }
  String out; serializeJson(d, out);
  server.send(200, "application/json", out);
}

// ------------------------------------------------------------------ Wi-Fi update (tools/ota.sh)
static const char otaKey[] = OTA_KEY;
static bool otaOk = false, otaBusy = false;
static String otaMsg;
static size_t otaSize = 0;
static int otaPct = -1;

static bool otaKeyOk() {
  size_t n = strlen(otaKey);
  String k = server.header("X-OTA-Key");
  if (n < 16 || k.length() != n) return false;
  uint8_t diff = 0;
  for (size_t i = 0; i < n; i++) diff |= (uint8_t)k[i] ^ (uint8_t)otaKey[i];
  return diff == 0;
}

static void otaScreen(int pct) {
  char b[32]; snprintf(b, sizeof(b), "%d%%", pct);
  if (pct == 0) message("Updating...", "Don't unplug me");
  gfx->fillRect(12, 150, 296, 30, PAL[0].bg);
  gfx->fillRect(12, 160, 296 * pct / 100, 8, PAL[3].acc);
}

static void handleUpload() {
  HTTPUpload &up = server.upload();
  if (up.status == UPLOAD_FILE_START) {
    otaOk = false; otaMsg = ""; otaPct = -1;
    if (!otaKeyOk()) { otaMsg = "Wrong or missing update key"; return; }
    otaSize = server.header("X-OTA-Size").toInt();
    if (!Update.begin(otaSize ? otaSize : UPDATE_SIZE_UNKNOWN, U_FLASH)) { otaMsg = Update.errorString(); return; }
    String md5 = server.header("X-OTA-MD5");
    if (md5.length() == 32) Update.setMD5(md5.c_str());
    otaBusy = true; otaScreen(0);
  } else if (up.status == UPLOAD_FILE_WRITE && otaBusy) {
    if (Update.write(up.buf, up.currentSize) != up.currentSize) { otaMsg = Update.errorString(); Update.abort(); otaBusy = false; return; }
    if (otaSize) { int p = Update.progress() * 100 / otaSize; if (p / 10 != otaPct / 10) { otaPct = p; otaScreen(p); } }
  } else if (up.status == UPLOAD_FILE_END && otaBusy) {
    otaBusy = false;
    if (Update.end(true)) otaOk = true; else otaMsg = Update.errorString();
  } else if (up.status == UPLOAD_FILE_ABORTED && otaBusy) {
    Update.abort(); otaBusy = false; otaMsg = "Upload cut off";
  }
}

static void handleUpdateDone() {
  if (!otaOk) {
    server.send(otaMsg == "Wrong or missing update key" ? 401 : 500, "text/plain", (otaMsg.length() ? otaMsg : String("No firmware received")) + "\n");
    dirty = true; gfx->fillScreen(PAL[curSt()].bg);
    return;
  }
  server.send(200, "text/plain", "ok, restarting\n");
  message("Update done", "Restarting...");
  delay(500);
  ESP.restart();
}

// ------------------------------------------------------------------ setup / loop
void setup() {
  Serial.begin(115200);
  pinMode(TFT_BL, OUTPUT); digitalWrite(TFT_BL, HIGH);  // full on: backlight PWM distorts the speaker
  ledcSetup(1, 5000, 8); ledcAttachPin(LED_R, 1);
  ledcSetup(2, 5000, 8); ledcAttachPin(LED_G, 2);
  ledcSetup(3, 5000, 8); ledcAttachPin(LED_B, 3);
  for (int c = 1; c <= 3; c++) ledcWrite(c, 255);
  gfx->begin(40000000);
  cv = new Arduino_Canvas(MASC_W, MASC_H, gfx, MASC_X, MASC_Y);
  cv->begin(GFX_SKIP_OUTPUT_BEGIN);
  pinMode(XPT_IRQ, INPUT); pinMode(XPT_CS, OUTPUT); digitalWrite(XPT_CS, HIGH);
  touchSPI.begin(XPT_CLK, XPT_MISO, XPT_MOSI, XPT_CS);
  prefs.begin("desklight", false);
  muted = prefs.getBool("muted", false);

  message("Connecting to WiFi...", "First time: join WiFi \"DeskLight-Setup\" on your phone");
  WiFiManager wm;
  wm.setTitle("Claude Desk Light");
  wm.setConfigPortalTimeout(0);
  wm.setAPCallback([](WiFiManager *) { message("Set up WiFi", "Join \"DeskLight-Setup\", then open 192.168.4.1"); });
  wm.autoConnect("DeskLight-Setup");
  WiFi.setSleep(false);
  MDNS.begin("desklight");
  MDNS.addService("http", "tcp", 80);
  server.on("/event", HTTP_POST, handleEvent);
  server.on("/state", HTTP_GET, handleState);
  server.on("/update", HTTP_POST, handleUpdateDone, handleUpload);
  static const char *hdrs[] = {"X-OTA-Key", "X-OTA-Size", "X-OTA-MD5"};
  server.collectHeaders(hdrs, 3);
  server.on("/", HTTP_GET, [] { server.send(200, "text/plain", "Claude desk light " FW_VERSION "\nPOST /event, GET /state\n"); });
  server.begin();
  Serial.printf("desk light %s at %s (desklight.local)\n", FW_VERSION, WiFi.localIP().toString().c_str());
  gfx->fillScreen(PAL[0].bg);
  dirty = true;
}

void loop() {
  server.handleClient();
  pollTouch();
  if (soundWanted >= 0) { St w = (St)soundWanted; soundWanted = -1; playSound(w); }
  static uint32_t lastFrame = 0, lastSec = 0;
  uint32_t now = millis();
  if (now - lastSec >= 1000) {
    lastSec = now; sweep();
    if (!dirty) { drawThirdLine(); drawChips(PAL[curSt()]); }
  }
  if (dirty) { dirty = false; drawStatic(); }
  if (now - lastFrame >= 50) { lastFrame = now; t++; drawMascot(curSt()); }
}
