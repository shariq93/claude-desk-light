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
#include <initializer_list>
#include "fonts/F13.h"
#include "fonts/F17.h"
#include "fonts/F27.h"

#define FW_VERSION "0.5.1"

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
#define EYE_H 172   // glow eyes on top, info strip below
#define BAND_H 86   // the eye area is drawn in two bands of 86 rows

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

// ------------------------------------------------------------------ glow eyes (approved 2026-12-17)
// The eye area (320x172) is drawn into a 320x86 canvas twice, top band then bottom band, so it
// fits in one free memory block. All drawing goes through the helpers below, which subtract the
// band's top (OY). The library clips shapes, but not text above the canvas: see eText.
static float OY = 0;
struct Col { float r, g, b; };
static const Col COLS[4] = {{154, 154, 166}, {151, 196, 89}, {250, 199, 117}, {133, 183, 235}};
static Col col = COLS[0];
static uint16_t A, A2, AGLOW;
static const uint16_t BLK = 0x0000, TEAR = rgb(0x85B7EB), PINK = rgb(0xED93B1), GOLD = rgb(0xFAC775);

static uint16_t c565(float r, float g, float b) {
  int R = constrain((int)r, 0, 255), G = constrain((int)g, 0, 255), B = constrain((int)b, 0, 255);
  return ((R & 0xF8) << 8) | ((G & 0xFC) << 3) | (B >> 3);
}
static uint16_t colF(float f) { return c565(col.r * f, col.g * f, col.b * f); }        // darker
static uint16_t colW(float f) { return c565(col.r + (255 - col.r) * f, col.g + (255 - col.g) * f, col.b + (255 - col.b) * f); }  // whiter

static void FR(float x, float y, float w, float h, uint16_t c) { if (w >= 1 && h >= 1) cv->fillRect(x, y - OY, w, h, c); }
static void FRR(float x, float y, float w, float h, float r, uint16_t c) {
  if (w < 2) return;
  if (h < 2) h = 2;
  r = fminf(r, fminf(w, h) / 2 - 0.5f);
  cv->fillRoundRect(x, y - OY, w, h, r < 0 ? 0 : (int)r, c);
}
static void DRR(float x, float y, float w, float h, float r, uint16_t c) {
  r = fminf(r, fminf(w, h) / 2 - 0.5f);
  cv->drawRoundRect(x, y - OY, w, h, r < 0 ? 0 : (int)r, c);
}
static void FC(float x, float y, float r, uint16_t c) { cv->fillCircle(x, y - OY, r, c); }
static void FT(float ax, float ay, float bx, float by, float cx, float cy, uint16_t c) {
  cv->fillTriangle(ax, ay - OY, bx, by - OY, cx, cy - OY, c);
}
static void thick(float x0, float y0, float x1, float y1, float w, uint16_t c) {
  float dx = x1 - x0, dy = y1 - y0, l = sqrtf(dx * dx + dy * dy);
  if (l >= 0.5f) {
    float nx = -dy / l * w / 2, ny = dx / l * w / 2;
    FT(x0 + nx, y0 + ny, x0 - nx, y0 - ny, x1 + nx, y1 + ny, c);
    FT(x0 - nx, y0 - ny, x1 + nx, y1 + ny, x1 - nx, y1 - ny, c);
  }
  FC(x0, y0, w / 2, c); FC(x1, y1, w / 2, c);
}
static void arcLine(float cx, float cy, float r, float a0, float a1, float w, uint16_t c) {
  const int n = 10;
  float px = cx + r * cosf(a0), py = cy + r * sinf(a0);
  for (int i = 1; i <= n; i++) {
    float a = a0 + (a1 - a0) * i / n, x = cx + r * cosf(a), y = cy + r * sinf(a);
    thick(px, py, x, y, w, c); px = x; py = y;
  }
}
static void heart(float x, float y, float r, uint16_t c) {
  FC(x - r * 0.5f, y - r * 0.25f, r * 0.56f, c);
  FC(x + r * 0.5f, y - r * 0.25f, r * 0.56f, c);
  FT(x - r * 1.04f, y - r * 0.05f, x + r * 1.04f, y - r * 0.05f, x, y + r * 0.95f, c);
}
static void star(float x, float y, float r, float rot, uint16_t c) {
  float px = 0, py = 0;
  for (int i = 0; i <= 10; i++) {
    float a = i / 10.0f * 2 * PI + rot - PI / 2, rr = (i % 2) ? r * 0.45f : r;
    float qx = x + rr * cosf(a), qy = y + rr * sinf(a);
    if (i) FT(x, y, px, py, qx, qy, c);
    px = qx; py = qy;
  }
}
// Text only when the whole string fits inside this band (a glyph above the canvas corrupts memory).
static void eText(const GFXfont *f, float x, float y, const char *s, uint16_t c) {
  cv->setFont(f);
  int16_t bx, by; uint16_t bw, bh;
  cv->getTextBounds(s, (int16_t)x, (int16_t)(y - OY), &bx, &by, &bw, &bh);
  if (bx < 0 || by < 0 || bx + bw > W || by + bh > BAND_H) return;
  cv->setTextColor(c); cv->setCursor((int16_t)x, (int16_t)(y - OY)); cv->print(s);
}

enum Mood : uint8_t { M_NONE, M_LOOK, M_GLANCE, M_YAWN, M_DOZE, M_PEEK, M_ROLL, M_THINK, M_AHA, M_READ,
                      M_TIRED, M_SWEAT, M_IMPATIENT, M_SAD, M_HEARTS, M_STARS, M_WINK };
enum Shape : uint8_t { SH_RECT, SH_HAPPY, SH_HEART, SH_STAR };
static Mood mood = M_NONE;
static int moodT = 0, moodLen = 1, dizzy = 0, giggle = 0, ouch[2] = {0, 0}, tapLook = 0;
static float tapX = 160, tapY = 86, lx = 0, ly = 0;
static uint32_t ent = 0;
static St eyeSt = S_IDLE;
static bool eyeLong = false;
static struct { float cx, cy, w, h, gap, lidA, lidD, bot, sq, offX, openL, ty; Shape shape; bool blink; } E;

struct Part { float x, y, vx, vy; int16_t l; uint16_t c; };
static Part parts[40];
static float frnd(float a, float b) { return a + (b - a) * (random(1000) / 1000.0f); }
static void burst() {
  static const uint16_t cc[4] = {rgb(0xFAC775), rgb(0x97C459), rgb(0x85B7EB), rgb(0xF0997B)};
  int k = 0;
  for (auto &p : parts) if (p.l <= 0 && k < 30) { p = {160, 90, frnd(-3.5f, 3.5f), frnd(-7, -1), 45, cc[k % 4]}; k++; }
}
static bool longJob() {
  return focus >= 0 && ss[focus].st == S_WORK && millis() - ss[focus].since > 15UL * 60 * 1000;
}
static Mood pick(std::initializer_list<Mood> m) { return *(m.begin() + random(m.size())); }

static void eyesUpdate(St s) {
  if (s != eyeSt) { eyeSt = s; ent = 0; mood = M_NONE; moodT = 0; if (s == S_DONE) burst(); }
  ent++;
  const Col &tc = COLS[s];
  col.r += (tc.r - col.r) * 0.12f; col.g += (tc.g - col.g) * 0.12f; col.b += (tc.b - col.b) * 0.12f;
  A = colF(1); A2 = colF(0.35f); AGLOW = colF(0.16f);
  bool lj = longJob(); eyeLong = lj;
  uint32_t waited = (s == S_NEED && focus >= 0) ? millis() - ss[focus].since : 0;

  if (moodT > 0 && --moodT == 0) mood = M_NONE;
  if (!mood && !dizzy && !giggle) {
    if (s == S_IDLE && t % 120 == 0) mood = pick({M_LOOK, M_GLANCE, M_YAWN, M_DOZE, M_PEEK, M_ROLL});
    if (s == S_WORK && !lj && t % 140 == 70) mood = pick({M_THINK, M_AHA, M_READ});
    if (lj && t % 120 == 60) mood = pick({M_TIRED, M_SWEAT});
    if (s == S_NEED && waited > 30000 && t % 70 == 0) mood = waited > 120000 ? M_SAD : M_IMPATIENT;
    if (s == S_DONE && ent > 60 && t % 400 == 200) mood = pick({M_HEARTS, M_STARS, M_WINK});  // now and then
    if (mood) moodT = moodLen = mood == M_DOZE ? 90 : 60;
  }
  float ph = mood ? (float)(moodLen - moodT) / moodLen : 0;

  float cx = 160, cy = 90, w = 66, h = 78, tx = 0, ty = 0, lidA = 0, lidD = 0, bot = 0, sq = 1, offX = 0, openL = 1;
  Shape shape = SH_RECT;
  if (s == S_IDLE) { h = 56; cy = 98; lidD = 20 + sinf(t / 22.0f) * 6; bot = 6; }
  if (s == S_WORK) { h = 60; tx = sinf(t / 14.0f) * 28; ty = 8; lidA = 0.18f; lidD = 14; }
  if (lj) { lidD = 26; lidA = -0.12f; tx *= 0.5f; }
  if (s == S_NEED) {
    h = 88; w = 70; cy = 88 + sinf(t / 4.0f) * 5; lidA = -0.25f; lidD = 4;
    if (ent < 12) sq = 1 + sinf(ent / 12.0f * PI) * 0.25f;
    ty = (t % 90 < 30) ? 22 : 0;  // glance down at the question
  }
  if (s == S_DONE) { cy = ent < 60 ? 86 - fabsf(sinf(ent / 6.0f)) * 8 : 86; shape = SH_HAPPY; }  // bounce for 3 s, then still
  switch (mood) {
    case M_LOOK: tx = sinf(ph * PI * 2) * 36; break;
    case M_GLANCE: tx = 0; ty = 0; lidD = 4; lidA = 0; break;
    case M_YAWN: h = 78 + sinf(ph * PI) * 20; lidD = 0; break;
    case M_DOZE: lidD = 20 + fminf(1, ph * 2) * 40; if (ph > 0.85f) { lidD = 0; h = 86; sq = 1.15f; } break;
    case M_PEEK: offX = sinf(ph * PI) * -210; if (ph > 0.45f && ph < 0.55f) offX = -198; break;
    case M_ROLL: tx = cosf(ph * PI * 2) * 24; ty = -fabsf(sinf(ph * PI)) * 20 - 6; lidD = 10; break;
    case M_THINK: tx = 26; ty = -18; lidA = 0.1f; break;
    case M_AHA: sq = 1 + sinf(ph * PI) * 0.3f; lidD = 0; break;
    case M_READ: ty = 10; tx = -30 + (t * 2) % 60; break;
    case M_TIRED: lidD = 34 + sinf(t / 6.0f) * 6; break;
    case M_IMPATIENT: lidA = 0.3f; lidD = 24; tx = (t % 20 < 10) ? -8 : 8; break;
    case M_SAD: lidA = -0.4f; lidD = 18; ty = 14; break;
    case M_HEARTS: shape = SH_HEART; break;
    case M_STARS: shape = SH_STAR; break;
    case M_WINK: shape = SH_RECT; openL = fabsf(cosf(ph * PI * 3)); break;
    default: break;
  }
  if (tapLook > 0) { tapLook--; tx = (tapX - 160) / 160 * 36; ty = (tapY - 100) / 100 * 22; lidD = fminf(lidD, 6); }
  if (giggle > 0) { giggle--; shape = SH_HAPPY; cy += sinf(giggle) * 3; }
  lx += (tx - lx) * 0.25f; ly += (ty - ly) * 0.25f;
  E = {cx, cy, w, h, 96, lidA, lidD, bot, sq, offX, openL, ty, shape, (t % 110) < 4 && s != S_IDLE && shape == SH_RECT};

  for (auto &p : parts) if (p.l > 0) { p.l--; p.x += p.vx; p.y += p.vy; p.vy += 0.22f; }
  if (dizzy > 0) dizzy--;
  for (int i = 0; i < 2; i++) if (ouch[i] > 0) ouch[i]--;
}

static void eyesDraw(St s) {
  cv->fillScreen(BLK);
  float cx = E.cx, cy = E.cy, w = E.w, h = E.h, gap = E.gap;
  if (s == S_NEED) {
    float a = (t % 30) / 30.0f;
    uint16_t rc = colF((1 - a) * 0.45f);
    float rx = cx - gap / 2 - w / 2 - 10 - a * 30, ry = cy - h / 2 - 10 - a * 20, rw = gap + w + 20 + a * 60, rh = h + 20 + a * 40;
    for (int k = 0; k < 3; k++) DRR(rx + k, ry + k, rw - 2 * k, rh - 2 * k, 30 - k, rc);
  }
  for (int i = 0; i < 2; i++) {
    float sd = i ? 1 : -1, hh = h * E.sq * (i ? 1 : E.openL);
    float ex = cx + sd * gap / 2 - w / 2 + lx + E.offX, ey = cy - hh / 2 + ly, dx = 0, dy = 0;
    if (dizzy > 0) { float a = t / 3.0f + (i ? PI : 0); dx = cosf(a) * 10; dy = sinf(a) * 8; }
    if (ouch[i] > 0) {
      float mx = ex + w / 2, my = ey + hh / 2;
      thick(ex + 10, my - 12, mx, my, 6, A); thick(mx, my, ex + 10, my + 12, 6, A);
      thick(ex + w - 10, my - 12, mx, my, 6, A); thick(mx, my, ex + w - 10, my + 12, 6, A);
      continue;
    }
    if (E.shape == SH_HAPPY) { arcLine(ex + w / 2, ey + hh / 2 + 22, 28, PI * 1.15f, PI * 1.85f, 14, A); continue; }
    if (E.shape == SH_HEART) { heart(ex + w / 2, ey + hh / 2, 30 * (1 + sinf(t / 3.0f) * 0.08f), PINK); continue; }
    if (E.shape == SH_STAR) { star(ex + w / 2, ey + hh / 2, 36, t / 20.0f, GOLD); continue; }
    FRR(ex - 10 + dx, ey - 10 + dy, w + 20, hh + 20, 26, AGLOW);
    FRR(ex + dx, ey + dy, w, E.blink ? 6 : hh, 22, A);
    if (mood == M_READ || (s == S_WORK && !eyeLong && !mood)) {
      for (int j = 0; j < 4; j++) {
        float yy = ey + dy + 14 + j * 10;
        if (yy < ey + hh - 8) FR(ex + dx + 10, yy, (t * 3 + j * 23 + i * 11) % (int)(w - 20), 3, A2);
      }
    }
    if (s == S_NEED || dizzy > 0) FC(ex + w / 2 + dx, ey + hh / 2 + dy + (E.ty > 10 ? 10 : 0), dizzy > 0 ? 6 : 11, BLK);
    if (!E.blink) FRR(ex + 10 + dx, ey + 8 + dy, 12, 8, 4, colW(0.55f));
    if (mood == M_AHA) star(ex + w - 8, ey + 6, 8, t / 5.0f, 0xFFFF);
    if (E.lidD > 0) {  // upper lid: a black slanted cut, like an eyebrow
      float a = E.lidA * sd, x0 = ex + dx - 6, x1 = ex + dx + w + 6, y0 = ey + dy - 6;
      float yl = ey + dy + E.lidD - a * w * 0.5f, yr = ey + dy + E.lidD + a * w * 0.5f;
      FT(x0, y0, x1, y0, x1, yr, BLK); FT(x0, y0, x1, yr, x0, yl, BLK);
    }
    if (E.bot > 0) FR(ex + dx - 6, ey + dy + hh - E.bot, w + 12, E.bot + 8, BLK);
  }
  if (dizzy > 0) for (int i = 0; i < 3; i++) { float a = t / 5.0f + i * 2.1f; star(cx + cosf(a) * 92, 36 + sinf(a) * 10, 6, t / 4.0f, A); }
  if (mood == M_THINK) for (int i = 0; i < 3; i++) FC(258 + i * 12, 30 - i * 6, 3 + i, fmodf(t / 6.0f + i, 3) < 1 ? A : colF(0.3f));
  if (mood == M_SWEAT || (eyeLong && t % 60 < 30)) {
    float y = 40 + (t % 60);
    FT(262, y - 9, 258, y - 1, 266, y - 1, TEAR); FC(262, y, 5, TEAR);
  }
  if (mood == M_IMPATIENT) eText(&F13, 250, 32, "ahem", A);
  if (mood == M_SAD && t % 40 < 30) FC(112 + lx, 150 + (t % 40) / 2, 4, TEAR);
  if (s == S_NEED && !mood) eText(&F27, 268, 56 + sinf(t / 3.0f) * 4, "?", A);
  if (s == S_IDLE && (mood == M_NONE || mood == M_DOZE)) {
    float z = fmodf(t / 18.0f, 3);
    eText(&F17, 236 + z * 10, 80 - z * 14, "z", colF(1 - z / 3));
  }
  if (giggle > 0) eText(&F13, 236, 36, "hehe", A);
  for (auto &p : parts) if (p.l > 0) FR(p.x, p.y, 4, 4, p.c);
}

static uint32_t frameMs = 0;
static void renderEyes() {
  uint32_t t0 = millis();
  St s = curSt();
  eyesUpdate(s);
  for (int b = 0; b < 2; b++) {
    OY = b * BAND_H;
    eyesDraw(s);
    gfx->draw16bitRGBBitmap(0, b * BAND_H, cv->getFramebuffer(), W, BAND_H);
  }
  frameMs = (frameMs * 7 + (millis() - t0)) / 8;
}

// ------------------------------------------------------------------ info strip (bottom 68 px)
static const uint16_t STRIP = rgb(0x121212), DETAIL = rgb(0xDDDDDD), DIM = rgb(0xAAAAAA);
static bool menuOpen = false;
static uint32_t menuAt = 0;

static void textRight(const GFXfont *f, const char *s, int xr, int y, int maxW, uint16_t c) {
  gfx->setFont(f);
  int16_t bx, by; uint16_t bw, bh;
  gfx->getTextBounds(s, 0, 0, &bx, &by, &bw, &bh);
  int w = bw > maxW ? maxW : bw;
  textFit(f, s, xr - w, y, maxW, c);
}

// right column: timer / took / waiting count, then the session dots (refreshed every second)
static void drawThirdLine() {
  gfx->fillRect(206, 201, W - 206, H - 201, STRIP);
  char line[32] = "";
  if (focus >= 0) {
    Sess &s = ss[focus];
    int waiting = 0;
    for (auto &o : ss) waiting += o.used && o.st == S_NEED;
    char d[20];
    if (s.st == S_WORK) fmtDur(millis() - s.since, line, sizeof(line));
    else if (s.st == S_NEED) snprintf(line, sizeof(line), waiting > 1 ? "+%d waiting" : (muted ? "muted" : ""), waiting - 1);
    else if (s.st == S_DONE && s.doneTook) { fmtDur(s.doneTook, d, sizeof(d)); snprintf(line, sizeof(line), "took %s", d); }
  } else {
    snprintf(line, sizeof(line), "%s", WiFi.localIP().toString().c_str());
  }
  textRight(&F13, line, W - 12, 214, 108, DIM);
  if (countUsed() < 2) return;
  bool on = (millis() / 500) & 1;
  int x = W - 19;
  for (int i = MAX_SESS - 1; i >= 0; i--) {
    if (!ss[i].used) continue;
    const Pal &q = PAL[ss[i].st];
    if (i == focus) gfx->drawCircle(x, 229, 9, DETAIL);
    gfx->fillCircle(x, 229, 6, ss[i].st == S_NEED && !on ? q.bar : q.acc);
    x -= 22;
  }
}

static void drawStatic() {
  St s = curSt();
  const Pal &p = PAL[s];
  gfx->fillRect(0, EYE_H, W, H - EYE_H, STRIP);
  textFit(&F17, p.title, 12, 195, 150, p.acc);
  char right[48];
  const char *proj = focus >= 0 && ss[focus].project[0] ? ss[focus].project : "";
  snprintf(right, sizeof(right), "%s%s", muted ? (proj[0] ? "mute  " : "mute") : "", proj);
  textRight(&F13, right, W - 12, 194, 140, p.acc);
  const char *detail = focus >= 0 ? ss[focus].detail : "Waiting for Claude";
  if (s == S_DONE && !detail[0]) detail = "Your turn";
  textWrap(detail, 12, 214, 190, 2, DETAIL);
  drawThirdLine();
  // RGB LED: dim glow in the state colour (active low)
  uint8_t lr = s == S_NEED ? 40 : 0, lg = s == S_WORK ? 25 : s == S_NEED ? 15 : 0, lb = s == S_DONE ? 40 : 0;
  ledcWrite(1, 255 - lr); ledcWrite(2, 255 - lg); ledcWrite(3, 255 - lb);
}

static void message(const char *a, const char *b) {
  gfx->fillScreen(PAL[0].bg);
  textFit(&F17, a, 12, 100, 296, PAL[0].lite);
  textFit(&F13, b, 12, 130, 296, PAL[0].acc);
}

// ------------------------------------------------------------------ menu (hold 2 s)
#define MENU_X 50
#define MENU_W 220
#define MENU_H 48
static int menuY(int i) { return 36 + i * 64; }
static void drawMenu() {
  const Pal &p = PAL[curSt()];
  gfx->fillScreen(BLK);
  const char *lbl[3] = {muted ? "Sound: off" : "Sound: on", "Clear finished", "Back"};
  gfx->setFont(&F17);
  for (int i = 0; i < 3; i++) {
    int y = menuY(i);
    gfx->drawRoundRect(MENU_X, y, MENU_W, MENU_H, 10, p.acc);
    gfx->drawRoundRect(MENU_X + 1, y + 1, MENU_W - 2, MENU_H - 2, 9, p.acc);
    int16_t bx, by; uint16_t bw, bh;
    gfx->getTextBounds(lbl[i], 0, 0, &bx, &by, &bw, &bh);
    gfx->setTextColor(0xFFFF); gfx->setCursor(MENU_X + MENU_W / 2 - bw / 2, y + 31); gfx->print(lbl[i]);
  }
}
static void openMenu() { menuOpen = true; menuAt = millis(); giggle = 0; drawMenu(); }
static void closeMenu() { menuOpen = false; gfx->fillScreen(BLK); dirty = true; }

// ------------------------------------------------------------------ touch handling
static void onTap(int x, int y) {
  if (menuOpen) {
    menuAt = millis();
    int k = -1;
    for (int i = 0; i < 3; i++) if (x >= MENU_X && x < MENU_X + MENU_W && y >= menuY(i) - 6 && y < menuY(i) + MENU_H + 6) k = i;
    if (k == 0) { muted = !muted; prefs.putBool("muted", muted); drawMenu(); }
    else if (k == 1) { for (auto &s : ss) if (s.used && s.st == S_DONE) s.used = false; pinned = -1; pickFocus(); closeMenu(); }
    else closeMenu();
    return;
  }
  static uint32_t lastTap = 0;
  uint32_t now = millis();
  if (y >= EYE_H) {  // tap the strip: show the next session
    if (countUsed() < 2) return;
    int start = focus < 0 ? 0 : focus;
    for (int k = 1; k <= MAX_SESS; k++) {
      int i = (start + k) % MAX_SESS;
      if (ss[i].used) { pinned = i; pinnedAt = now; break; }
    }
    pickFocus(); dirty = true;
    return;
  }
  if (now - lastTap < 350) { dizzy = 60; lastTap = 0; return; }  // double tap
  lastTap = now;
  for (int i = 0; i < 2; i++) {
    float ex = 160 + (i ? 48 : -48) + lx;
    if (fabsf(x - ex) < 38 && fabsf(y - E.cy - ly) < 46) { ouch[i] = 30; return; }
  }
  tapX = x; tapY = y; tapLook = 45;
}

static void pollTouch() {
  static bool down = false, held = false;
  static uint32_t lastSeen = 0, downAt = 0, lastSample = 0;
  static int lx0, ly0;
  uint32_t now = millis();
  if (now - lastSample < 20) return;
  lastSample = now;
  int x, y;
  if (touchRead(x, y)) {
    lastSeen = now; lx0 = x; ly0 = y;
    if (!down) { down = true; held = false; downAt = now; }
    uint32_t d = now - downAt;
    if (d > 400 && !menuOpen && y < EYE_H) { giggle = 12; held = true; }  // finger resting on it: giggles
    if (d > 2000 && !menuOpen) { openMenu(); held = true; }               // keep holding: menu
    if (d > 10000) {  // hold 10 s: forget WiFi and restart setup
      message("Forgetting WiFi...", "Restarting into setup mode");
      WiFiManager wm; wm.resetSettings(); delay(1000); ESP.restart();
    }
  } else if (down && now - lastSeen > 80) {
    down = false;
    if (!held) onTap(lx0, ly0);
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
  d["uptime"] = millis() / 1000; d["frameMs"] = frameMs; d["maxBlock"] = ESP.getMaxAllocHeap(); d["rssi"] = WiFi.RSSI();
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
  cv = new Arduino_Canvas(W, BAND_H, gfx, 0, 0);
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
  gfx->fillScreen(BLK);
  dirty = true;
}

void loop() {
  server.handleClient();
  pollTouch();
  if (soundWanted >= 0) { St w = (St)soundWanted; soundWanted = -1; playSound(w); }
  static uint32_t lastFrame = 0, lastTick = 0;
  uint32_t now = millis();
  if (now - lastTick >= 500) {  // twice a second: drop stale sessions, timer, blinking session dots
    lastTick = now; sweep();
    if (!menuOpen && !dirty) drawThirdLine();
  }
  if (menuOpen) { if (now - menuAt > 10000) closeMenu(); return; }
  if (dirty) { dirty = false; drawStatic(); }
  if (now - lastFrame >= 50) { lastFrame = now; t++; renderEyes(); }
}
