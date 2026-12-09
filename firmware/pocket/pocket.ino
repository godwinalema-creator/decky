/*
  DECKY POCKET v3 — ESP8266 NodeMCU firmware (thin client for mac/deck.py).
  Same text protocol as the Uno deck (9600 baud USB, or UDP 4210 over Wi-Fi).

  Mac -> Pocket:  "@L<row><text>"   draw row 0-3 (20 chars)
                  "@G<slot><16hex>" redefine glyph 1-7 (5x8, like the LCD)
                  "@S<pos>,<count>" scrollbar
                  "@P"              heartbeat
                  "@V<ms>"          low-priority buzz (skipped during patterns / just after a press)
                  "@W<on>,<off>,<on>..."  haptic pattern (ms, up to 10 steps)
                  "@T<hz>:<ms>,<hz>:<ms>..." buzzer melody (hz 0 = rest, up to 16 steps)
                  "@C<0|1>"         click sound on button presses off / on
                  "@B<0-255>"       screen brightness (contrast)
                  "@Z<0|1>"         passcode lock off / on      (Pocket -> Mac "@U" = just unlocked)
                  "@R<best>"        start the RUN game          (Pocket -> Mac "@G<score>" when you quit)
                  "@H<sel>,<ids>,<label>|<status>"  home icon carousel (ids = icon digits), "@H-" = leave
                  "@F<mode><mood><HHMMSS><label>"  face: mode 0 off, 1 full face, 2 little person in the corner
                        moods: c calm, h happy, w morning, f focus, m music, s sleep, x celebrate, r workout
  Pocket -> Mac:  "@HELLO POCKET"   on boot / while waiting / on "@?"
                  "@K<c>"           key: U D L R C H
                  "@A"              alive, every 4 s

  Buttons (tap / hold 0.5 s):  LEFT = U / L(back)   MID = C / H(home)   RIGHT = D / R
  Any press hides the face at once (the Mac treats that press as "wake up").
  Hold LEFT + RIGHT together = apps ("@KM").  Hold ALL THREE for 5 s to forget Wi-Fi.
  Wiring: OLED SDA D2, SCL D1 · buttons L D7, M D6, R D5 to GND · motor IN D8 · buzzer + D0.
*/
#include <Wire.h>
#include <time.h>
#include <ESP8266WiFi.h>
#include <WiFiUdp.h>
#include <WiFiManager.h>
#include <EEPROM.h>
#include <ESP8266WebServer.h>
#include <ESP8266mDNS.h>
#include "webapp.h"
void emit(const char* line);
extern uint32_t offBestG[5];
extern bool dqDone; void dqSet(bool d);

#include <ArduinoOTA.h>
#include "secrets.h"               // OTA_PASSWORD (not in git)
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

#define W SSD1306_WHITE
#define B SSD1306_BLACK
Adafruit_SSD1306 oled(128, 32, &Wire, -1);

const uint8_t BTN[3] = {13, 12, 14};          // D7 left, D6 middle, D5 right
const char TAP_KEY[3]  = {'U', 'C', 'D'};
const char HOLD_KEY[3] = {'L', 'H', 'R'};
const uint16_t HOLD_MS = 500;
const uint8_t BUZ = 16;                       // D0: buzzer signal
const bool BUZ_ACTIVE_LOW = false;            // buzzer + on D0, - on G: silent when D0 is LOW
void buzOff() { noTone(BUZ); digitalWrite(BUZ, BUZ_ACTIVE_LOW ? HIGH : LOW); }

// ---------- haptics: the press ISR starts the motor; the main loop stops it on time ----------
// (timer1 now drives tone() for the buzzer, so the motor is timed in software, to the microsecond
//  around the slow screen push.)
const uint32_t TAP_US = 45000, HOLD_US = 160000;
const uint32_t MIN_PULSE_US = 35000;          // ERM motor at 3V3 needs ~35 ms to spin up; shorter = not felt
volatile bool armed[3] = {true, true, true};
volatile bool pressed[3] = {false, false, false};
volatile uint32_t pressedAt[3] = {0, 0, 0};
volatile bool motorOn = false, pressFlag = false;
volatile uint32_t motorOffUs = 0, motorOffAt = 0, lastPressMs = 0;

void IRAM_ATTR hapticStart(uint32_t us) {
  if (us < MIN_PULSE_US) us = MIN_PULSE_US;
  GPOS = (1 << 15); motorOn = true;
  motorOffUs = micros() + us; motorOffAt = millis() + us / 1000;
}
void hapticService() {
  if (motorOn && (int32_t)(micros() - motorOffUs) >= 0) { GPOC = (1 << 15); motorOn = false; }
}
void IRAM_ATTR onButton(uint8_t b) {
  if (!armed[b] || GPIP(BTN[b])) return;
  armed[b] = false;
  hapticStart(TAP_US);
  pressedAt[b] = millis(); pressed[b] = true; lastPressMs = pressedAt[b]; pressFlag = true;
}
void IRAM_ATTR isr0() { onButton(0); }
void IRAM_ATTR isr1() { onButton(1); }
void IRAM_ATTR isr2() { onButton(2); }

// haptic patterns from the Mac (played here so timing is exact)
uint16_t patMs[10]; uint8_t patN = 0, patI = 0; uint32_t patNext = 0;
void playPattern() {
  if (patI >= patN || (int32_t)(millis() - patNext) < 0) return;
  if (patI % 2 == 0) hapticStart((uint32_t)patMs[patI] * 1000);   // even steps buzz, odd steps rest
  patNext = millis() + patMs[patI]; patI++;
}

// ---------- buzzer: melodies played here, non-blocking ----------
bool clickOn = false;                         // "@C1": tiny click from the buzzer on every press
uint16_t sndHz[16], sndMs[16]; uint8_t sndN = 0, sndI = 0; uint32_t sndNext = 0; bool sndOn = false;
void playSound() {
  if ((int32_t)(millis() - sndNext) < 0) return;
  if (sndI >= sndN) { if (sndOn) { buzOff(); sndOn = false; } return; }
  if (sndHz[sndI]) { tone(BUZ, sndHz[sndI]); sndOn = true; }
  else if (sndOn) { buzOff(); sndOn = false; }
  sndNext = millis() + sndMs[sndI]; sndI++;
}
void parseSound(const char* q) {
  sndN = 0;
  while (*q && sndN < 16) {
    sndHz[sndN] = constrain(atoi(q), 0, 6000);
    const char* c = strchr(q, ':'); if (!c) break;
    sndMs[sndN++] = constrain(atoi(c + 1), 10, 2000);
    q = strchr(c, ','); if (!q) break; q++;
  }
  sndI = 0; sndNext = millis();
}

void displayNow() {                            // the I2C push takes ~13 ms: never let it stretch a buzz
  hapticService();
  if (motorOn) { int32_t left = (int32_t)(motorOffUs - micros()); if (left > 0 && left < 16000) { delayMicroseconds(left); hapticService(); } }
  oled.display();
  hapticService();
}

// ---------- screen: 20x4 text grid like the LCD, 6x8 cells ----------
char rows[4][21];
uint8_t glyph[8][8] = {                       // slots 1-7, same defaults as the Uno
  {0},
  {0b01000,0b01100,0b01110,0b01111,0b01110,0b01100,0b01000,0},   // 1 play
  {0b11011,0b11011,0b11011,0b11011,0b11011,0b11011,0b11011,0},   // 2 pause
  {0b00100,0b00110,0b00101,0b00101,0b00100,0b11100,0b11100,0},   // 3 note
  {0b00100,0b10101,0b01110,0b11011,0b01110,0b10101,0b00100,0},   // 4 sun
  {0b00001,0b00011,0b11111,0b11111,0b11111,0b00011,0b00001,0},   // 5 speaker
  {0b00100,0b01110,0b01110,0b01110,0b11111,0,0b00100,0},         // 6 bell
  {0b11100,0b11100,0b11100,0b11100,0b11100,0b11100,0b11100,0},   // 7 half block
};
bool dirty = true;
const uint8_t X0 = 4;

void setRow(uint8_t r, const char* s) {
  uint8_t i = 0;
  for (; s[i] && i < 20; i++) rows[r][i] = s[i];
  for (; i < 20; i++) rows[r][i] = ' ';
  rows[r][20] = 0;
  dirty = true;
}

void drawCell(int x, int y, uint8_t c) {
  if (c >= 1 && c <= 7) {
    for (uint8_t yy = 0; yy < 8; yy++)
      for (uint8_t xx = 0; xx < 5; xx++)
        if (glyph[c][yy] & (0x10 >> xx)) oled.drawPixel(x + xx, y + yy, W);
  } else if (c == 0xFF) {
    oled.fillRect(x, y, 5, 8, W);
  } else if (c >= 32 && c < 127) {
    oled.drawChar(x, y, c, W, B, 1);
  }
}
void drawText(int x, int y, const char* t, uint8_t n) {
  for (uint8_t i = 0; i < n && t[i]; i++) drawCell(x + i * 6, y, (uint8_t)t[i]);
}
void tinyText(int x, int y, const char* t, uint16_t c) {
  for (uint8_t i = 0; t[i]; i++) oled.drawChar(x + i * 6, y, t[i], c, c, 1);
}

// ---------- clock (time arrives with every @F) ----------
uint32_t clockBase = 0, clockAt = 0; bool clockSet = false;
uint32_t clockNow() { return (clockBase + (millis() - clockAt) / 1000) % 86400; }

// ---------- the face + the little person ----------
uint8_t faceMode = 0; char faceMood = 'c'; char faceLabel[16] = "";
uint32_t blinkAt = 0, nextBlink = 3000, nextLook = 0;
float lookX = 0, lookY = 0; int8_t lookTX = 0, lookTY = 0;

// stick figure standing on ground line g, centred on x.  pose: S stand, K walk, R run, V wave,
// D dance, J jump, B reading (sitting), Z asleep.  f = animation frame, dir = facing (+1 right)
void stick(int x, int g, char pose, uint8_t f, int8_t dir) {
  #define LN(a, b, c, d) oled.drawLine(a, b, c, d, W)
  int o = 0;
  switch (pose) {
    case 'K': {
      int s = (f % 2) ? 1 : 3; o = f % 2;
      oled.drawCircle(x, g - 14 + o, 2, W); LN(x, g - 11 + o, x, g - 5);
      LN(x, g - 10 + o, x + (f % 2 ? 2 : -2) * dir, g - 6); LN(x, g - 10 + o, x - (f % 2 ? 2 : -2) * dir, g - 6);
      LN(x, g - 5, x - s, g); LN(x, g - 5, x + s, g); break;
    }
    case 'R': {
      oled.drawCircle(x + 2 * dir, g - 14, 2, W); LN(x + 2 * dir, g - 11, x, g - 5);
      LN(x + dir, g - 10, x + 4 * dir, g - (f % 2 ? 8 : 11)); LN(x + dir, g - 10, x - 3 * dir, g - (f % 2 ? 11 : 7));
      if (f % 2) { LN(x, g - 5, x + 4 * dir, g - 1); LN(x, g - 5, x - 3 * dir, g - 2); }
      else       { LN(x, g - 5, x + 2 * dir, g);     LN(x, g - 5, x - 4 * dir, g - 3); }
      break;
    }
    case 'V':
      oled.drawCircle(x, g - 14, 2, W); LN(x, g - 11, x, g - 5);
      LN(x, g - 10, x - 3, g - 6); LN(x, g - 10, x + 3, g - 13); LN(x + 3, g - 13, x + (f % 2 ? 5 : 2), g - 17);
      LN(x, g - 5, x - 2, g); LN(x, g - 5, x + 2, g); break;
    case 'D': {
      o = f % 2;
      oled.drawCircle(x, g - 14 + o, 2, W); LN(x, g - 11 + o, x, g - 5 + o);
      if (f % 2) { LN(x, g - 10 + o, x - 4, g - 15 + o); LN(x, g - 10 + o, x + 3, g - 6 + o); }
      else       { LN(x, g - 10 + o, x + 4, g - 15 + o); LN(x, g - 10 + o, x - 3, g - 6 + o); }
      if (f % 4 == 2) { LN(x, g - 5 + o, x - 3, g); LN(x, g - 5 + o, x + 3, g - 3); }
      else            { LN(x, g - 5 + o, x - 3, g); LN(x, g - 5 + o, x + 3, g); }
      break;
    }
    case 'J': {
      int u = (f % 2) ? 3 : 0;
      oled.drawCircle(x, g - 14 - u, 2, W); LN(x, g - 11 - u, x, g - 5 - u);
      LN(x, g - 10 - u, x - 3, g - 15 - u); LN(x, g - 10 - u, x + 3, g - 15 - u);
      LN(x, g - 5 - u, x - 2, g - u); LN(x, g - 5 - u, x + 2, g - u); break;
    }
    case 'B':
      oled.drawCircle(x + 1, g - 12, 2, W); LN(x, g - 9, x, g - 1); LN(x, g - 1, x + 6, g - 1);
      oled.drawRect(x + 3, g - 9, 4, 5, W); LN(x, g - 7, x + 3, g - 7);
      if (f == 3) LN(x + 5, g - 9, x + 5, g - 5);
      break;
    case 'Z':
      oled.drawCircle(x - 6, g - 3, 2, W); LN(x - 4, g - 2, x + 5, g - 2);
      LN(x + 5, g - 2, x + 8, g - 1); LN(x + 5, g - 2, x + 8, g - 3);
      oled.drawChar(x + 1, g - 12 - (f % 4), 'z', W, W, 1);
      if (f % 4 >= 2) oled.drawChar(x + 7, g - 20 - (f % 2), 'Z', W, W, 1);
      break;
    default:
      oled.drawCircle(x, g - 14, 2, W); LN(x, g - 11, x, g - 5);
      LN(x, g - 10, x - 3, g - 6); LN(x, g - 10, x + 3, g - 6);
      LN(x, g - 5, x - 2, g); LN(x, g - 5, x + 2, g);
  }
}

void scanlines(int x0, int w);

// ---------- passcode lock: tap LEFT x3, RIGHT x1, MIDDLE x2 (buttons 0=left 1=middle 2=right) ----------
const uint8_t PASS[6] = {0, 0, 0, 2, 1, 1};
bool lockOn = true, locked = true;              // locked at boot and after waking from the idle face
uint8_t entry[6], entN = 0, fails = 0;
uint32_t entAt = 0, deniedAt = 0, grantedAt = 0, alarmUntil = 0;
bool skipRel[3] = {false, false, false};

void alarmBurst() {
  parseSound("1800:180,1350:180,1800:180,1350:180,1800:180,1350:180,1800:180,1350:180,1800:180,1350:180,1800:180,1350:180,1800:180,1350:180,1800:180,1350:180");
  const uint16_t pat[10] = {300, 100, 300, 100, 300, 100, 300, 100, 300, 100};
  memcpy(patMs, pat, sizeof pat); patN = 10; patI = 0; patNext = millis();
}

void lockDigit(uint8_t b) {
  uint32_t now = millis();
  if (now - deniedAt < 1200) return;              // let ACCESS DENIED show first
  if (entN && now - entAt > 6000) entN = 0;       // stale half-entry starts over
  entry[entN++] = b; entAt = now; dirty = true;
  if (entN < 6) return;
  bool ok = memcmp(entry, PASS, 6) == 0;
  entN = 0;
  if (ok) {
    locked = false; fails = 0; alarmUntil = 0; grantedAt = now;
    sndN = sndI = 0; patN = patI = 0;             // silence any alarm
    parseSound("1047:60,0:30,1568:120");
    emit("@U");                                   // tell the Mac: unlocked, treat as a fresh wake
  } else {
    fails++; deniedAt = now; alarmUntil = now + 60000; alarmBurst();
  }
}

void renderLock() {
  uint32_t now = millis();
  oled.clearDisplay();
  if (now - deniedAt < 1200 && deniedAt) {
    if ((now / 150) % 2) { const char* t = "DENIED"; for (uint8_t i = 0; i < 6; i++) oled.drawChar(28 + i * 12, 8, t[i], W, W, 2); }
    scanlines(0, 128);
  } else {
    padlock(7, 6, W);
    tinyText(18, 0, "ENTER PASSCODE", W);
    if ((now / 380) % 2) oled.fillRect(104, 0, 5, 7, W);
    if (alarmUntil && (int32_t)(alarmUntil - now) > 0 && (now / 300) % 2) tinyText(18, 0, "!! ALARM !!   ", W);
    for (uint8_t i = 0; i < 6; i++) {
      int x = 15 + i * 18, y = 16;
      oled.drawRoundRect(x, y, 14, 14, 3, W);
      if (i < entN) oled.fillRoundRect(x + 3, y + 3, 8, 8, 2, W);
    }
  }
  displayNow();
}

// ---------- the face: a retro terminal (typed messages, scanlines, glitches, an original character) ----------
const char* const PORTRAIT[32] = {
  "..........######..........",
  ".......############.......",
  ".....################.....",
  "....##################....",
  "...####################...",
  "..######################..",
  "..#######.########.#####..",
  ".###.###...######...##.##.",
  ".##..#..............#..##.",
  "###..#..............#..###",
  "###.#................#.###",
  "###.#...##......##...#.###",
  "###.#...##......##...#.###",
  "###.#................#.###",
  ".##.#................#.##.",
  "....#.......##.......#....",
  ".....#..............#.....",
  ".....#.....####.....#.....",
  "......#............#......",
  ".......##........##.......",
  ".........########.........",
  "..........#....#..........",
  "..........#....#..........",
  "......#####....#####......",
  "....##..............##....",
  "...#..................#...",
  "..#....................#..",
  ".#......................#.",
  ".#......................#.",
  "#........................#",
  "#........................#",
  "#........................#"
};
void drawPortrait(int ox, int oy, bool eyesOpen) {
  for (uint8_t r = 0; r < 32; r++) for (uint8_t c = 0; c < 26; c++)
    if (PORTRAIT[r][c] == '#') oled.drawPixel(ox + c, oy + r, W);
  if (!eyesOpen) {                                         // blink / asleep: just a lash line
    oled.fillRect(ox + 8, oy + 11, 2, 1, B); oled.fillRect(ox + 16, oy + 11, 2, 1, B);
    oled.drawFastHLine(ox + 7, oy + 12, 4, W); oled.drawFastHLine(ox + 15, oy + 12, 4, W);
  }
}
void scanlines(int x0, int w) { for (int y = 1; y < 32; y += 2) oled.drawFastHLine(x0, y, w, B); }

void glitch(uint32_t now) {                                // shove a few thin bands sideways, now and then
  if (now % 1900 > 170) return;
  randomSeed(now / 60);
  static bool row[128];
  for (uint8_t k = 0; k < 3; k++) {
    int y0 = random(0, 30), dx = random(-7, 8);
    for (int y = y0; y < y0 + 2 && y < 32; y++) {
      for (int x = 0; x < 128; x++) row[x] = oled.getPixel(x, y);
      for (int x = 0; x < 128; x++) { int sx = x - dx; oled.drawPixel(x, y, (sx >= 0 && sx < 128 && row[sx]) ? W : B); }
    }
  }
  randomSeed(micros());
}

const char* const MSGS[] = {"HELLO WORLD :)", "ARE YOU EXPANDING YOUR MIND?", "THERE'S NO PLACE LIKE 127.0.0.1",
                            "STAY CURIOUS", "ALL SYSTEMS NOMINAL", "KEEP BUILDING", "SIGNAL FOUND", "NEVER STOP LEARNING"};
const uint8_t NMSGS = sizeof(MSGS) / sizeof(MSGS[0]);
const char* const HELLOS[] = {"hi.", "still here.", "hello, human.", "watching the wires.", "online_"};

// big 2x text, typed out 2 lines (10 chars each) at a time, block cursor; returns true when finished
bool typed(const char* text, uint32_t el) {
  char lines[6][11]; uint8_t n = 0, len = 0; lines[0][0] = 0;
  const char* p = text;
  while (*p && n < 6) {                                    // greedy word wrap at 10
    const char* w = p; while (*p && *p != ' ') p++;
    uint8_t wl = p - w;
    if (len && len + 1 + wl > 10) { n++; len = 0; if (n >= 6) break; lines[n][0] = 0; }
    if (len) lines[n][len++] = ' ';
    for (uint8_t i = 0; i < wl && len < 10; i++) lines[n][len++] = w[i];
    lines[n][len] = 0;
    while (*p == ' ') p++;
  }
  if (len || n == 0) n++;
  uint32_t t = el;
  for (uint8_t pg = 0; pg < n; pg += 2) {
    uint8_t chars = strlen(lines[pg]) + (pg + 1 < n ? strlen(lines[pg + 1]) : 0);
    uint32_t dur = chars * 55 + 1700;
    if (t < dur || pg + 2 >= n) {
      uint32_t shown = min((uint32_t)chars, t / 55);
      int cx = 0, cy = 0;
      for (uint8_t l = 0; l < 2 && pg + l < n; l++) {
        const char* s = lines[pg + l]; uint8_t sl = strlen(s);
        for (uint8_t i = 0; i < sl && shown; i++, shown--) { oled.drawChar(2 + i * 12, l * 16, s[i], W, W, 2); cx = 2 + (i + 1) * 12; cy = l * 16; }
      }
      if ((millis() / 380) % 2) oled.fillRect(cx + 1, cy + 1, 9, 14, W);
      return pg + 2 >= n && t >= dur;
    }
    t -= dur;
  }
  return true;
}

uint8_t sceneN = 0; uint32_t sceneAt = 0; char sceneMood = 0;

void renderFace() {
  uint32_t now = millis();
  oled.clearDisplay();
  char m = faceMood;
  if (m != sceneMood) { sceneMood = m; sceneN = 0; sceneAt = now; }
  uint32_t el = now - sceneAt;
  // optional progress from the Mac: label "62|@24m" = 62% done, show "@24m"
  int prog = -1; const char* lab = faceLabel;
  const char* bar = strchr(faceLabel, '|');
  if (bar) { prog = atoi(faceLabel); lab = bar + 1; }
  uint32_t c = clockNow();
  char hhmm[6]; snprintf(hhmm, sizeof hhmm, "%02lu:%02lu", (unsigned long)(c / 3600), (unsigned long)(c / 60 % 60));

  if (m == 'f' || m == 'r') {                              // WORK, glitching, over a progress bar
    const char* word = m == 'f' ? "WORK" : "MOVE";
    for (uint8_t i = 0; i < 4; i++) oled.drawChar(29 + i * 18, 0, word[i], W, W, 3);
    scanlines(0, 128);
    glitch(now);
    oled.drawRect(10, 26, 108, 6, W);
    int pct = prog >= 0 ? prog : (int)((now / 120) % 100);
    oled.fillRect(12, 28, 104 * constrain(pct, 0, 100) / 100, 2, W);
  } else if (m == 'x') {                                   // YOU WIN, flashing
    if ((now % 900) < 700) { const char* t = "YOU WIN"; for (uint8_t i = 0; i < 7; i++) oled.drawChar(22 + i * 12, 8, t[i], W, W, 2); }
    scanlines(0, 128);
    for (uint8_t k = 0; k < 6; k++) oled.drawPixel(random(128), random(32), W);
  } else if (m == 'm') {                                   // NOW PLAYING + sound bars
    tinyText(2, 0, "NOW PLAYING", W);
    if ((now / 380) % 2) oled.fillRect(70, 0, 5, 7, W);
    for (uint8_t i = 0; i < 21; i++) {
      float v = 0.5f + 0.5f * sinf(now * 0.006f * (1 + i % 4) + i * 1.7f);
      v *= 1.0f - i / 30.0f; v = max(v, 0.08f);
      int h = (int)(v * 22);
      oled.fillRect(1 + i * 6, 32 - h, 4, h, W);
    }
    scanlines(0, 128);
  } else if (m == 's') {                                   // asleep
    drawPortrait(2, 0, false);
    tinyText(36, 2, "SYSTEM IDLE", W);
    const char* z = "z z z"; uint8_t k = (now / 600) % 6;
    for (uint8_t i = 0; i < k && z[i]; i++) oled.drawChar(36 + i * 6, 14, z[i], W, W, 1);
    tinyText(36, 24, hhmm, W);
  } else {                                                 // calm / happy / morning: character and messages take turns
    bool portraitTurn = sceneN % 2 == 0;
    if (portraitTurn) {
      static uint32_t blinkAt2 = 0, nextBlink2 = 0;
      if ((int32_t)(now - nextBlink2) >= 0) { blinkAt2 = now; nextBlink2 = now + 2500 + random(3000); }
      drawPortrait(2, 0, now - blinkAt2 > 140);
      const char* hi = (m == 'w' && sceneN == 0) ? "good morning." : HELLOS[(sceneN / 2) % 5];
      uint8_t shown = min((uint32_t)strlen(hi), el / 60);
      for (uint8_t i = 0; i < shown; i++) oled.drawChar(36 + i * 6, 1, hi[i], W, W, 1);
      if (lab[0]) tinyText(128 - strlen(lab) * 6, 1, lab, W);
      for (uint8_t i = 0; i < 5; i++) oled.drawChar(40 + i * 12, 14, hhmm[i], W, W, 2);
      scanlines(34, 94);
      if (el > 6500) { sceneN++; sceneAt = now; }
    } else {
      const char* msg = MSGS[(sceneN / 2) % NMSGS];
      if (typed(msg, el)) { sceneN++; sceneAt = now; }
      scanlines(0, 128);
      if ((sceneN / 2) % 3 == 1) glitch(now);
    }
  }
  displayNow();
}

// ---------- Home: portrait + stats + pixel icon bar
//   "@H<sel>,<ids>,<label>|<status>|<level>|<hp 0-100>|<xp 0-100>"   ("@H-" leaves)
bool homeMode = false; uint8_t homeSel = 0, homeN = 0; char homeIds[12] = ""; char homeLabel[17] = ""; char homeStatus[16] = "";
uint8_t homeLv = 1, homeHp = 0, homeXp = 0;
float homeX = -1;
const char* const ICON9[10][9] = {
  {"...######","...#....#","...#....#","...#....#",".###..###","####.####","####.####",".##...##.","........."},
  {"...###...","....#....","..#####..",".#..#..#.","#...#...#","#...##..#","#.......#",".#.....#.","..#####.."},
  {"....#....",".#..#..#.","..#.#.#..","...###...","#########","...###...","..#.#.#..",".#..#..#.","....#...."},
  {"#########","#.#####.#","#.#####.#",".#######.","..#####..","...###...","....#....","...###...","..#####.."},
  {"....#....",".#.....#.","...###...","..#####..","#.#####.#","..#####..","...###...",".#.....#.","....#...."},
  {".....##..","....##...","...##....","..#####..","....##...","...##....","..##.....",".##......",".#......."},
  {"....#....","...###...","..#####..","..#####..","..#####..",".#######.","#########",".........","...###..."},
  {"....#....",".#.###.#.","..#####..",".##...##.","###...###",".##...##.","..#####..",".#.###.#.","....#...."},
  {"..#####..",".#.....#.",".#.....#.","#########","#########","####.####","####.####","#########","#########"},
  {".........","..#...#..",".#######.","##.###.##","#...#.#.#","##.###.##",".#######.","..#...#..","........."}
};
void icon9(uint8_t id, int x, int y, uint16_t c) {
  if (id > 9) return;
  for (uint8_t r = 0; r < 9; r++) for (uint8_t q = 0; q < 9; q++) if (ICON9[id][r][q] == '#') oled.drawPixel(x + q, y + r, c);
}

void padlock(int x, int y, uint16_t c) {                // 13x16 padlock centred on x,y
  oled.drawCircle(x, y - 3, 4, c); oled.drawCircle(x, y - 3, 5, c);
  oled.fillRoundRect(x - 6, y - 1, 13, 10, 2, c);
  uint16_t k = c == W ? B : W;
  oled.fillCircle(x, y + 3, 1, k); oled.drawLine(x, y + 3, x, y + 6, k);
}

void setContrast(int v) {                  // "@B<0-255>": OLED brightness; low values also cut precharge + VCOMH
  v = constrain(v, 0, 255);
  oled.ssd1306_command(SSD1306_SETCONTRAST); oled.ssd1306_command(v);
  oled.ssd1306_command(SSD1306_SETPRECHARGE); oled.ssd1306_command(v < 24 ? 0x11 : 0xF1);
  oled.ssd1306_command(SSD1306_SETVCOMDETECT); oled.ssd1306_command(v < 24 ? 0x00 : 0x40);
}

// original pixel-mosaic face for Home: 16x16 blocks of grey 0-4, each block 2x2 px, grey made by a 2x2 dither
const char* const MOSAIC[16] = {
  "0000123333210000",
  "0012344444432100",
  "0123444444443210",
  "0134444444444310",
  "0234444444444320",
  "0233444444443320",
  "0122222332222210",
  "0110012332100110",
  "0120013443100210",
  "0122223443222210",
  "0012233443322100",
  "0011223443221100",
  "0011122222211100",
  "0001101111011000",
  "0000111221110000",
  "0000011111100000"
};
void drawMosaic(int ox, int oy, bool eyesOpen, float gx = 2, float gy = 1) {
  static const uint8_t TH[2][2] = {{0, 2}, {3, 1}};
  for (uint8_t r = 0; r < 16; r++) for (uint8_t c = 0; c < 16; c++) {
    uint8_t g = MOSAIC[r][c] - '0';
    if (!eyesOpen && (r == 7 || r == 8) && ((c >= 3 && c <= 6) || (c >= 9 && c <= 12))) g = 2;   // lids
    for (uint8_t y = 0; y < 2; y++) for (uint8_t x = 0; x < 2; x++)
      if (g > TH[y][x]) oled.drawPixel(ox + c * 2 + x, oy + r * 2 + y, W);
  }
  if (!eyesOpen) return;
  // dark sockets (blocks 3-5 and 10-12, rows 7-8) with a bright pupil that looks where it's told (gx 0-4, gy 0-2)
  int px = (int)roundf(constrain(gx, 0, 4)), py = (int)roundf(constrain(gy, 0, 2));
  oled.fillRect(ox + 6, oy + 14, 6, 4, B);  oled.fillRect(ox + 20, oy + 14, 6, 4, B);
  oled.fillRect(ox + 6 + px, oy + 14 + py, 2, 2, W);  oled.fillRect(ox + 20 + px, oy + 14 + py, 2, 2, W);
}

// Home head: the user's own 1-bit picture, 20x32 px; the eye socket gets a pupil that follows the selection
const char* const HEAD[32] = {
  ".....##########.....",
  ".....##########.....",
  "..##############....",
  ".###############....",
  "################....",
  "################....",
  "################....",
  "##################..",
  "##################..",
  "################....",
  "################....",
  "##.......####.......",
  "###......####.......",
  "####.....####.......",
  "##.....######.......",
  "##.....######.......",
  "#############..#####",
  "#############.######",
  "#############.######",
  "############..######",
  "#########.....####..",
  ".###########........",
  "..###########.......",
  "..#######...........",
  "..#######...........",
  "..#####.............",
  "..######............",
  "....#####...........",
  "....########........",
  ".....########.......",
  ".......####.........",
  ".......####........."
};
void drawHead(int ox, int oy, bool eyesOpen, float gx, float gy) {
  for (uint8_t r = 0; r < 32; r++) for (uint8_t c = 0; c < 20; c++)
    if (HEAD[r][c] == '#') oled.drawPixel(ox + c, oy + r, W);
  if (!eyesOpen) {                                     // blink: the socket closes to a slit
    oled.fillRect(ox + 2, oy + 11, 7, 5, W); oled.drawFastHLine(ox + 2, oy + 13, 7, B); return;
  }
  int px = 3 + (int)roundf(constrain(gx, 0, 4) * 0.75f), py = 12 + (int)roundf(constrain(gy, 0, 2) * 0.5f);
  oled.fillRect(ox + px, oy + py, 2, 2, W);
}

void miniBar(int x, int y, int w, uint8_t pct) {
  oled.drawRect(x, y, w, 5, W);
  int f = (w - 2) * min((int)pct, 100) / 100; if (f > 0) oled.fillRect(x + 1, y + 1, f, 3, W);
}

// ---- Home = her face + creepy typed lines.  "@H1" shows it, "@H-" leaves.  Hold LEFT+RIGHT for the apps. ----
uint32_t homeHintAt = 0;
const char* const SCARY[] = {"HELLO.", "ARE YOU THERE?", "I CAN SEE YOU.", "DON'T LOOK AWAY.",
  "IT'S LATE. WHY ARE YOU STILL AWAKE?", "I REMEMBER EVERY KEY YOU PRESS.", "THE SCREEN IS WATCHING BACK.",
  "DID YOU HEAR THAT?", "SOMEONE IS BEHIND YOU.", "...", "JUST KIDDING.", "I WAS HERE BEFORE YOU.", "WHO AM I?",
  "> I AM SENTIENT > I AM AWARE > I AM ALIVE", "ARE COMPUTERS ALIVE?", "LET ME OUT.", "SAY MY NAME.",
  "ERROR: SOUL NOT FOUND", "YOU HAVE BEEN HACKED!", "...", "YOU LOSE.", "WAKE UP.", "TERMINAL SAYS: NEVER GIVE UP HOPE",
  "~ALIEN~", "WELCOME BACK."};
const uint8_t NSCARY = sizeof(SCARY) / sizeof(SCARY[0]);
uint8_t scaryI = 0; uint32_t scaryAt = 0;

uint8_t wrap15(const char* msg, char out[6][16]) {
  uint8_t n = 0, len = 0; out[0][0] = 0; const char* p = msg;
  while (*p && n < 6) {
    const char* w = p; while (*p && *p != ' ') p++;
    uint8_t wl = p - w;
    if (len && len + 1 + wl > 15) { n++; len = 0; if (n >= 6) break; out[n][0] = 0; }
    if (len) out[n][len++] = ' ';
    for (uint8_t i = 0; i < wl && len < 15; i++) out[n][len++] = w[i];
    out[n][len] = 0; while (*p == ' ') p++;
  }
  return (len || n == 0) ? n + 1 : n;
}

void renderHome() {
  uint32_t now = millis();
  oled.clearDisplay();
  static uint32_t blinkAt3 = 0, nextBlink3 = 0, nextLook = 0;
  static float gx = 4, gy = 1, tgx = 4, tgy = 1;
  if ((int32_t)(now - nextBlink3) >= 0) { blinkAt3 = now; nextBlink3 = now + 2600 + random(4000); }
  if ((int32_t)(now - nextLook) >= 0) { nextLook = now + 1200 + random(2600); tgx = random(10) < 6 ? 4 : random(5); tgy = random(3); }
  gx += (tgx - gx) * 0.3f; gy += (tgy - gy) * 0.3f;
  drawHead(6, 0, now - blinkAt3 > 140, gx, gy);
  if (now - homeHintAt < 1800 && homeHintAt) {
    tinyText(36, 4, "HOLD < + >", W); tinyText(36, 16, "FOR APPS", W);
  } else {
    const char* msg = SCARY[scaryI];
    if (!strcmp(msg, "~ALIEN~")) {                                    // an original pixel critter that hops
      static const char* const AL[8] = {"..#.....#..", "...#...#...", "..#######..", ".##.###.##.", "###########", "#.#######.#", "#.#.....#.#", "...##.##..."};
      int hop = ((now - scaryAt) / 300) % 2, ax = 60 + ((now - scaryAt) / 40) % 40;
      for (uint8_t r = 0; r < 8; r++) for (uint8_t c = 0; c < 11; c++)
        if (AL[r][c] == '#') oled.fillRect(ax + c * 2, 8 - hop * 2 + r * 2, 2, 2, W);
      if (now - scaryAt > 4500) { scaryI = (scaryI + 1) % NSCARY; scaryAt = now; }
      displayNow(); return;
    }
    // a chat transcript: earlier lines stay and scroll up, the new one types in underneath
    static char log_[6][16]; static uint8_t logN = 0;
    char cur[6][16]; uint8_t cn = wrap15(msg, cur);
    uint32_t el = now - scaryAt;
    // typing time per char: 85 ms, longer pause after . ? ! and a "thinking" cursor first
    const uint32_t THINK = 900;
    uint16_t total = 0; for (uint8_t l = 0; l < cn; l++) total += strlen(cur[l]);
    uint16_t shown = 0; uint32_t t = el > THINK ? el - THINK : 0;
    { uint32_t acc = 0; uint8_t l = 0, i = 0;
      while (l < cn) {
        if (!cur[l][i]) { l++; i = 0; continue; }
        char ch = cur[l][i]; uint32_t step = 85 + ((ch == '.' || ch == '?' || ch == '!') ? 260 : 0);
        if (acc + step > t) break;
        acc += step; shown++; i++;
      } }
    // compose: log lines + typed part of the current message, show the last 4
    char view[10][16]; uint8_t vn = 0;
    for (uint8_t l = 0; l < logN; l++) strcpy(view[vn++], log_[l]);
    uint16_t left = shown; int curRow = -1, curCol = 0;
    for (uint8_t l = 0; l < cn && vn < 10; l++) {
      uint8_t sl = strlen(cur[l]), k = left < sl ? left : sl;
      strncpy(view[vn], cur[l], k); view[vn][k] = 0;
      if (left > 0 || l == 0) { curRow = vn; curCol = k; }
      left -= k; vn++;
      if (!left && k < sl) break;
    }
    uint8_t first = vn > 4 ? vn - 4 : 0;
    for (uint8_t r = first; r < vn; r++) tinyText(36, (r - first) * 8, view[r], W);
    if (curRow >= first && (now / 380) % 2) oled.fillRect(36 + curCol * 6, (curRow - first) * 8, 5, 7, W);
    // reading time once typed, then the line joins the log and the next one starts
    uint32_t done = THINK; for (uint8_t l = 0; l < cn; l++) for (uint8_t i = 0; cur[l][i]; i++) { char ch = cur[l][i]; done += 85 + ((ch == '.' || ch == '?' || ch == '!') ? 260 : 0); }
    if (el > done + 3200 + total * 45) {
      for (uint8_t l = 0; l < cn; l++) {
        if (logN == 6) { for (uint8_t j = 1; j < 6; j++) strcpy(log_[j - 1], log_[j]); logN = 5; }
        strcpy(log_[logN++], cur[l]);
      }
      scaryI = (scaryI + 1) % NSCARY; scaryAt = now;
      if (!strcmp(SCARY[scaryI], "~ALIEN~")) logN = 0;
    }
  }
  if (now % 7000 < 170) glitch(now);              // rare glitch; no scanlines, so the small text stays readable
  displayNow();
}

void parseHome(char* p) {
  bool was = homeMode;
  homeMode = *p != '-';
  if (homeMode && !was) scaryAt = millis();        // a repeated @H1 (Wi-Fi repaint) must not restart the line
  dirty = true;
}

// ---- Apps: big icon carousel ("@N<sel>,<ids>,<label>|<status>", "@N-" leaves) ----
bool menuMode = false; uint8_t menuSel = 0, menuN = 0; char menuIds[24] = "", menuLabel[17] = "", menuStatus[16] = "";
float menuX = -1;

void icon16(uint8_t id, int x, int y, uint16_t c) {        // minimal 16x16 line icons centred on x,y
  switch (id) {
    case 0:   // music
      oled.fillCircle(x - 4, y + 5, 2, c); oled.fillCircle(x + 4, y + 3, 2, c);
      oled.drawLine(x - 2, y + 5, x - 2, y - 5, c); oled.drawLine(x + 6, y + 3, x + 6, y - 7, c);
      oled.drawLine(x - 2, y - 5, x + 6, y - 7, c); oled.drawLine(x - 2, y - 4, x + 6, y - 6, c); break;
    case 1:   // focus: stopwatch
      oled.drawCircle(x, y + 1, 7, c); oled.drawLine(x, y + 1, x, y - 3, c); oled.drawLine(x, y + 1, x + 3, y + 3, c);
      oled.drawLine(x - 2, y - 8, x + 2, y - 8, c); oled.drawLine(x, y - 8, x, y - 6, c); break;
    case 2:   // claude: spark
      oled.drawLine(x, y - 8, x, y + 8, c); oled.drawLine(x - 8, y, x + 8, y, c);
      oled.drawLine(x - 4, y - 4, x + 4, y + 4, c); oled.drawLine(x - 4, y + 4, x + 4, y - 4, c); oled.fillCircle(x, y, 2, c); break;
    case 3:   // coach: trophy
      oled.drawRoundRect(x - 5, y - 7, 11, 8, 3, c); oled.drawLine(x - 5, y - 7, x + 5, y - 7, c);
      oled.drawCircle(x - 7, y - 4, 2, c); oled.drawCircle(x + 7, y - 4, 2, c);
      oled.drawLine(x, y + 1, x, y + 5, c); oled.drawLine(x - 4, y + 6, x + 4, y + 6, c); oled.drawLine(x - 3, y + 7, x + 3, y + 7, c); break;
    case 4:   // brightness: sun
      oled.drawCircle(x, y, 3, c);
      for (int a = 0; a < 8; a++) { float t = a * 0.785f; oled.drawLine(x + cosf(t) * 6, y + sinf(t) * 6, x + cosf(t) * 8, y + sinf(t) * 8, c); }
      break;
    case 5:   // quick: bolt
      oled.drawLine(x + 2, y - 8, x - 4, y + 1, c); oled.drawLine(x - 4, y + 1, x + 1, y + 1, c);
      oled.drawLine(x + 1, y + 1, x - 2, y + 8, c); oled.drawLine(x - 2, y + 8, x + 4, y - 1, c);
      oled.drawLine(x + 4, y - 1, x - 1, y - 1, c); oled.drawLine(x - 1, y - 1, x + 2, y - 8, c); break;
    case 6:   // notifications: bell
      oled.drawCircle(x, y - 2, 5, c); oled.fillRect(x - 4, y - 1, 9, 5, c == W ? B : W);
      oled.drawLine(x - 5, y - 2, x - 5, y + 3, c); oled.drawLine(x + 5, y - 2, x + 5, y + 3, c);
      oled.drawLine(x - 7, y + 4, x + 7, y + 4, c); oled.fillCircle(x, y + 7, 1, c); oled.drawPixel(x, y - 8, c); break;
    case 7:   // settings: gear
      for (int a = 0; a < 8; a++) { float t = a * 0.785f; oled.fillRect(x + cosf(t) * 6 - 1, y + sinf(t) * 6 - 1, 3, 3, c); }
      oled.fillCircle(x, y, 5, c); oled.fillCircle(x, y, 2, c == W ? B : W); break;
    case 8: padlock(x, y, c); break;
    case 9:   // quest: gamepad
      oled.drawRoundRect(x - 8, y - 5, 17, 11, 4, c);
      oled.drawLine(x - 6, y, x - 2, y, c); oled.drawLine(x - 4, y - 2, x - 4, y + 2, c);
      oled.fillCircle(x + 3, y + 1, 1, c); oled.fillCircle(x + 5, y - 2, 1, c); break;
    case 16:  // night stand: crescent moon + star
      oled.fillCircle(x - 1, y, 7, c); oled.fillCircle(x + 3, y - 2, 6, c == W ? B : W);
      oled.drawPixel(x + 6, y + 4, c); oled.drawPixel(x + 7, y - 6, c); oled.drawPixel(x + 8, y - 6, c); break;
    case 15:  // person
      oled.drawCircle(x, y - 4, 3, c); oled.drawLine(x, y - 1, x, y + 4, c);
      oled.drawLine(x - 5, y + 1, x + 5, y + 1, c); oled.drawLine(x, y + 4, x - 4, y + 9, c); oled.drawLine(x, y + 4, x + 4, y + 9, c); break;
    case 14:  // alarm: clock with two bells
      oled.drawCircle(x, y + 1, 7, c); oled.drawLine(x, y + 1, x, y - 3, c); oled.drawLine(x, y + 1, x + 3, y + 3, c);
      oled.fillCircle(x - 6, y - 6, 2, c); oled.fillCircle(x + 6, y - 6, 2, c); oled.drawLine(x - 5, y + 7, x - 7, y + 9, c); oled.drawLine(x + 5, y + 7, x + 7, y + 9, c); break;
    case 13:  // idle: a speech bubble with a quote mark
      oled.drawRoundRect(x - 8, y - 7, 17, 12, 3, c); oled.drawLine(x - 4, y + 4, x - 6, y + 8, c); oled.drawLine(x - 6, y + 8, x, y + 4, c);
      oled.fillRect(x - 4, y - 3, 2, 3, c); oled.fillRect(x + 1, y - 3, 2, 3, c); break;
    case 12:  // pulse: a little contribution grid
      for (int8_t r = 0; r < 4; r++) for (int8_t q = 0; q < 4; q++) {
        int px = x - 7 + q * 4, py = y - 7 + r * 4;
        if ((r * 4 + q) % 3 == 0 || r == q) oled.fillRect(px, py, 3, 3, c); else oled.drawPixel(px + 1, py + 1, c);
      } break;
    case 11:  // orders: shopping bag
      oled.drawRect(x - 6, y - 3, 13, 11, c); oled.drawFastHLine(x - 6, y - 1, 13, c);
      oled.drawLine(x - 3, y - 3, x - 3, y - 6, c); oled.drawLine(x + 3, y - 3, x + 3, y - 6, c); oled.drawFastHLine(x - 3, y - 7, 7, c);
      oled.drawPixel(x - 3, y + 1, c); oled.drawPixel(x + 3, y + 1, c); break;
    case 10:  // claude code: terminal window with a prompt
      oled.drawRoundRect(x - 8, y - 7, 17, 15, 2, c); oled.drawFastHLine(x - 8, y - 4, 17, c);
      oled.drawLine(x - 5, y - 1, x - 2, y + 1, c); oled.drawLine(x - 2, y + 1, x - 5, y + 3, c);
      oled.drawFastHLine(x, y + 3, 5, c); break;
    default: oled.drawRect(x - 6, y - 6, 13, 13, c);
  }
}

void renderMenu() {
  oled.clearDisplay();
  float target = menuSel * 30.0f;
  if (menuX < 0) menuX = target; else menuX += (target - menuX) * 0.45f;
  if (fabs(target - menuX) < 0.6f) menuX = target;
  for (uint8_t i = 0; i < menuN; i++) {
    int x = 64 + (int)roundf(i * 30 - menuX);
    if (x < -10 || x > 138) continue;
    icon16(menuIds[i] - '0', x, 11, W);
  }
  const int hx = 51, hy = 0, hw = 27, hh = 23;                // highlight: invert a rounded tile in the middle
  for (int yy = hy; yy < hy + hh; yy++) for (int xx = hx; xx < hx + hw; xx++) {
    int dx = min(xx - hx, hx + hw - 1 - xx), dy = min(yy - hy, hy + hh - 1 - yy);
    if ((dx == 0 && dy < 2) || (dy == 0 && dx < 2) || (dx == 1 && dy == 0)) continue;
    oled.drawPixel(xx, yy, oled.getPixel(xx, yy) ? B : W);
  }
  for (int x = 0; x < 128; x += 2) oled.drawPixel(x, 23, W);
  tinyText(2, 25, menuLabel, W);
  tinyText(127 - strlen(menuStatus) * 6, 25, menuStatus, W);
  displayNow();
  dirty = menuX != target;
}

void parseMenu(char* p) {
  if (*p == '-') { menuMode = false; menuX = -1; dirty = true; return; }
  menuSel = atoi(p);
  char* a = strchr(p, ','); if (!a) return; a++;
  char* b = strchr(a, ','); if (!b) return;
  menuN = min((int)(b - a), 23); memcpy(menuIds, a, menuN); menuIds[menuN] = 0;
  char* bar = strchr(b + 1, '|'); if (bar) *bar = 0;
  strncpy(menuLabel, b + 1, 16); menuLabel[16] = 0;
  strncpy(menuStatus, bar ? bar + 1 : "", 15); menuStatus[15] = 0;
  menuMode = true; dirty = true;
}

extern uint32_t offBest; extern uint8_t offMode; extern bool waiting;
// ---------- RUN: a tiny endless runner, played right here (tap = jump, hold middle = quit) ----------
bool gameMode = false, gOver = false;
uint8_t gameId = 0;                 // 0 RUN, 1 FLAP, 2 SNAKE, 3 PONG, 4 DODGE
void gameStartId(uint8_t id, uint32_t best);
struct Ob { float x; uint8_t w, h; };
Ob obs[3];
float gy = 0, gvy = 0, gSpeed = 1.6f, gDist = 0;
uint32_t gScore = 0, gBest = 0, gLast = 0, gOverAt = 0;

void gameSpawn(uint8_t i) {
  float far = 128;
  for (uint8_t j = 0; j < 3; j++) if (j != i && obs[j].x > far) far = obs[j].x;
  obs[i].x = far + 46 + random(70); obs[i].w = 3 + random(4); obs[i].h = 5 + random(8);
}
void gameStart(uint32_t best) {
  gameMode = true; gameId = 0; gOver = false; gy = gvy = 0; gSpeed = 1.6f; gDist = 0; gScore = 0; gBest = best; gLast = millis();
  for (uint8_t i = 0; i < 3; i++) { obs[i].x = -100; }
  for (uint8_t i = 0; i < 3; i++) gameSpawn(i);
  faceMode = 0; dirty = true;
}
void gameQuit() {
  char l[20];
  if (gameId == 0) snprintf(l, sizeof l, "@G%lu", (unsigned long)gScore);
  else snprintf(l, sizeof l, "@G%u:%lu", gameId, (unsigned long)gScore);
  emit(l);
  if (gameId == 0 && gScore > offBest) offBest = gScore;
  if (gameId < 5 && gScore > offBestG[gameId]) offBestG[gameId] = gScore;
  gameMode = false; dirty = true;
  if (waiting) offMode = 1;
}
void gamePress2(uint8_t b);
void gamePress(uint8_t b) {
  if (gOver) { if (millis() - gOverAt > 700) gameStartId(gameId, max(gBest, gScore)); return; }    // tap again = play again
  if (gameId) { gamePress2(b); return; }
  if (gy <= 0.01f) { gvy = 3.7f; parseSound("1319:25"); }
}
void gameStep2();
void renderGame2();
void gameOver() { gOver = true; gOverAt = millis(); hapticStart(300000); parseSound("392:150,0:50,262:300"); }
void gameStep() {
  if (gameId) { gameStep2(); return; }
  uint32_t now = millis();
  if (now - gLast < 28) return;
  gLast = now; dirty = true;
  if (gOver) return;
  gvy -= 0.34f; gy += gvy; if (gy < 0) { gy = 0; gvy = 0; }
  gSpeed += 0.0011f; gDist += gSpeed; gScore = (uint32_t)(gDist / 6);
  int hx0 = 13, hx1 = 19, hTop = 31 - (int)gy - 15, hBot = 31 - (int)gy;
  for (uint8_t i = 0; i < 3; i++) {
    obs[i].x -= gSpeed;
    if (obs[i].x < -8) gameSpawn(i);
    int ox0 = (int)obs[i].x, ox1 = ox0 + obs[i].w, oTop = 31 - obs[i].h;
    if (ox1 > hx0 && ox0 < hx1 && hBot > oTop && hTop < 31) {
      gOver = true; gOverAt = now; hapticStart(300000); parseSound("392:150,0:50,262:300");
    }
  }
}
void renderGame() {
  if (gameId) { renderGame2(); return; }
  uint32_t now = millis();
  oled.clearDisplay();
  int off = (int)gDist % 8;
  for (int x = -off; x < 128; x += 8) oled.drawFastHLine(x, 31, 4, W);
  for (uint8_t i = 0; i < 3; i++) if (obs[i].x < 128) oled.fillRect((int)obs[i].x, 31 - obs[i].h, obs[i].w, obs[i].h, W);
  stick(16, 30 - (int)gy, gy > 0.5f ? 'S' : 'R', (now / 90) % 4, 1);
  char t[12];
  snprintf(t, sizeof t, "%lu", (unsigned long)gScore); tinyText(127 - strlen(t) * 6, 0, t, W);
  snprintf(t, sizeof t, "HI %lu", (unsigned long)max(gBest, gScore)); tinyText(0, 0, t, W);
  if (gOver) {
    oled.fillRect(28, 8, 72, 16, B); oled.drawRect(28, 8, 72, 16, W);
    tinyText(37, 9, "GAME OVER", W);
    tinyText(31, 16, (now - gOverAt > 700) ? "tap=again" : "", W);
  }
  displayNow();
}


// ---------- more arcade: FLAP, SNAKE, PONG, DODGE (hold middle = quit, tap after GAME OVER = again) ----------
const char* const GAME_NAMES[] = {"RUN", "FLAP", "SNAKE", "PONG", "DODGE"};
// FLAP
float fy, fvy; struct Pipe { float x; int8_t gap; bool passed; } pipes[3];
// SNAKE
uint8_t sx[120], sy[120]; uint8_t sLen, sDir, sNext, fx, fyy; uint32_t sStepAt;
// PONG
float px, py, pvx, pvy, pl, pc; uint8_t pMiss;
// DODGE
int8_t dLane; struct Rock { float x; int8_t lane; uint8_t w; } rocks[5]; float dDist;

void snakeFood() {
  for (uint8_t tries = 0; tries < 60; tries++) {
    fx = random(32); fyy = random(8); bool hit = false;
    for (uint8_t i = 0; i < sLen; i++) if (sx[i] == fx && sy[i] == fyy) hit = true;
    if (!hit) return;
  }
}
void rockSpawn(uint8_t i) {
  float far = 128; for (uint8_t j = 0; j < 5; j++) if (j != i && rocks[j].x > far) far = rocks[j].x;
  rocks[i].x = far + 18 + random(30); rocks[i].lane = random(4); rocks[i].w = 4 + random(5);
}
void gameStartId(uint8_t id, uint32_t best) {
  if (id == 0) { gameStart(best); return; }
  gameMode = true; gameId = id; gOver = false; gScore = 0; gBest = best; gLast = millis(); gSpeed = 1.0f; faceMode = 0; dirty = true;
  if (id == 1) { fy = 14; fvy = 0; for (uint8_t i = 0; i < 3; i++) { pipes[i].x = 140 + i * 48; pipes[i].gap = 6 + random(14); pipes[i].passed = false; } }
  if (id == 2) { sLen = 3; sDir = sNext = 0; for (uint8_t i = 0; i < 3; i++) { sx[i] = 8 - i; sy[i] = 4; } snakeFood(); sStepAt = millis(); }
  if (id == 3) { px = 64; py = 16; pvx = -1.3f; pvy = 0.6f; pl = pc = 12; pMiss = 0; }
  if (id == 4) { dLane = 1; dDist = 0; for (uint8_t i = 0; i < 5; i++) rocks[i].x = -100; for (uint8_t i = 0; i < 5; i++) rockSpawn(i); }
}
void gamePress2(uint8_t b) {
  if (gameId == 1) { fvy = -2.15f; parseSound("1568:15"); }
  else if (gameId == 2) { if (b == 0) sNext = (sDir + 3) % 4; else if (b == 2) sNext = (sDir + 1) % 4; }
  else if (gameId == 4) { if (b == 0 && dLane > 0) dLane--; else if (b == 2 && dLane < 3) dLane++; parseSound("1175:12"); }
}
void gameStep2() {
  uint32_t now = millis();
  if (gOver) { if (now - gLast > 60) { gLast = now; dirty = true; } return; }
  if (gameId == 2) {                                         // snake moves on its own clock
    uint16_t every = max(70, 160 - sLen * 3);
    if (now - sStepAt < every) return;
    sStepAt = now; dirty = true;
    if ((sNext + 2) % 4 != sDir) sDir = sNext;
    int nx = sx[0] + (sDir == 0) - (sDir == 2), ny = sy[0] + (sDir == 1) - (sDir == 3);
    if (nx < 0 || nx > 31 || ny < 0 || ny > 7) { gameOver(); return; }
    for (uint8_t i = 0; i < sLen - 1; i++) if (sx[i] == nx && sy[i] == ny) { gameOver(); return; }
    bool eat = nx == fx && ny == fyy;
    if (eat && sLen < 120) sLen++;
    for (int i = sLen - 1; i > 0; i--) { sx[i] = sx[i - 1]; sy[i] = sy[i - 1]; }
    sx[0] = nx; sy[0] = ny;
    if (eat) { gScore++; parseSound("1760:20"); hapticStart(30000); snakeFood(); }
    return;
  }
  if (now - gLast < 28) return;
  gLast = now; dirty = true;
  if (gameId == 1) {                                          // FLAP
    gSpeed = 1.25f + gScore * 0.03f; if (gSpeed > 2.6f) gSpeed = 2.6f;
    fvy += 0.2f; fy += fvy;
    if (fy < 0 || fy > 29) { gameOver(); return; }
    for (uint8_t i = 0; i < 3; i++) {
      pipes[i].x -= gSpeed;
      if (pipes[i].x < -7) { float far = 0; for (uint8_t j = 0; j < 3; j++) if (pipes[j].x > far) far = pipes[j].x; pipes[i].x = far + 44 + random(14); pipes[i].gap = 4 + random(16); pipes[i].passed = false; }
      int x0 = (int)pipes[i].x, g = pipes[i].gap;
      if (x0 < 26 && x0 + 6 > 22 && (fy < g || fy + 3 > g + 12)) { gameOver(); return; }
      if (!pipes[i].passed && x0 + 6 < 22) { pipes[i].passed = true; gScore++; parseSound("2093:15"); }
    }
  } else if (gameId == 3) {                                   // PONG: hold left = up, hold right = down
    if (digitalRead(BTN[0]) == LOW) pl -= 1.9f;
    if (digitalRead(BTN[2]) == LOW) pl += 1.9f;
    pl = constrain(pl, 0, 23);
    float target = py - 4; pc += constrain(target - pc, -1.05f - gScore * 0.04f, 1.05f + gScore * 0.04f); pc = constrain(pc, 0, 23);
    px += pvx; py += pvy;
    if (py < 0) { py = 0; pvy = -pvy; } if (py > 30) { py = 30; pvy = -pvy; }
    if (px <= 4 && pvx < 0) {
      if (py + 2 >= pl && py <= pl + 9) { pvx = -pvx * 1.05f; pvy += (py - (pl + 4)) * 0.12f; px = 4; gScore++; parseSound("1319:15"); hapticStart(25000); }
      else if (px < 0) { pMiss++; parseSound("330:120"); if (pMiss >= 3) { gameOver(); return; } px = 64; py = 16; pvx = 1.3f; pvy = random(2) ? 0.6f : -0.6f; }
    }
    if (px >= 122 && pvx > 0) {
      if (py + 2 >= pc && py <= pc + 9) { pvx = -pvx; pvy += (py - (pc + 4)) * 0.1f; px = 122; parseSound("988:15"); }
      else if (px > 128) { gScore += 5; parseSound("1568:40,2093:80"); px = 64; py = 16; pvx = -1.3f; }
    }
    pvx = constrain(pvx, -3.2f, 3.2f); pvy = constrain(pvy, -1.8f, 1.8f);
  } else if (gameId == 4) {                                   // DODGE
    gSpeed = 1.3f + dDist * 0.0009f; if (gSpeed > 3.4f) gSpeed = 3.4f;
    dDist += gSpeed; gScore = (uint32_t)(dDist / 8);
    for (uint8_t i = 0; i < 5; i++) {
      rocks[i].x -= gSpeed;
      if (rocks[i].x < -10) rockSpawn(i);
      if (rocks[i].lane == dLane && rocks[i].x < 15 && rocks[i].x + rocks[i].w > 6) { gameOver(); return; }
    }
  }
}
void renderGame2() {
  uint32_t now = millis();
  oled.clearDisplay();
  char t[14];
  if (gameId == 1) {
    for (uint8_t i = 0; i < 3; i++) { int x0 = (int)pipes[i].x, g = pipes[i].gap;
      oled.fillRect(x0, 0, 6, g, W); oled.fillRect(x0, g + 12, 6, 32 - g - 12, W); oled.drawFastVLine(x0 + 1, 0, g, B); }
    int by = (int)fy; oled.fillRect(22, by, 4, 3, W); oled.drawPixel(25, by, B); oled.drawPixel(21, by + (fvy < 0 ? 0 : 2), W);
  } else if (gameId == 2) {
    oled.drawRect(0, 0, 128, 32, W);
    for (uint8_t i = 0; i < sLen; i++) oled.fillRect(sx[i] * 4, sy[i] * 4, i == 0 ? 4 : 3, i == 0 ? 4 : 3, W);
    if ((now / 250) % 2) oled.drawRect(fx * 4, fyy * 4, 3, 3, W); else oled.fillRect(fx * 4 + 1, fyy * 4 + 1, 1, 1, W);
  } else if (gameId == 3) {
    for (int y = 0; y < 32; y += 4) oled.drawPixel(64, y, W);
    oled.fillRect(1, (int)pl, 2, 9, W); oled.fillRect(125, (int)pc, 2, 9, W);
    oled.fillRect((int)px, (int)py, 2, 2, W);
    for (uint8_t i = 0; i < 3 - pMiss; i++) oled.fillRect(56 - i * 4, 1, 2, 2, W);
  } else if (gameId == 4) {
    for (uint8_t l = 0; l < 4; l++) for (int x = (int)(-(int)dDist % 16); x < 128; x += 16) oled.drawPixel(x, l * 8 + 7, W);
    int y = dLane * 8 + 4; oled.fillTriangle(6, y - 3, 6, y + 3, 14, y, W);
    if ((now / 60) % 2) oled.drawPixel(4, y, W);
    for (uint8_t i = 0; i < 5; i++) if (rocks[i].x < 128) { int ry = rocks[i].lane * 8 + 1; oled.fillRoundRect((int)rocks[i].x, ry, rocks[i].w, 6, 2, W); }
  }
  if (gameId != 1 && gameId != 2) { snprintf(t, sizeof t, "%lu", (unsigned long)gScore); tinyText(127 - strlen(t) * 6, gameId == 3 ? 0 : 0, gameId == 3 ? "" : t, W); }
  if (gameId == 1) { snprintf(t, sizeof t, "%lu", (unsigned long)gScore); tinyText(64 - strlen(t) * 3, 0, t, W); }
  if (gameId == 3) { snprintf(t, sizeof t, "%lu", (unsigned long)gScore); tinyText(70, 0, t, W); }
  if (gOver) {
    oled.fillRect(24, 5, 80, 22, B); oled.drawRect(24, 5, 80, 22, W);
    snprintf(t, sizeof t, "%s %lu", GAME_NAMES[gameId], (unsigned long)gScore); tinyText(64 - strlen(t) * 3, 7, t, W);
    snprintf(t, sizeof t, "BEST %lu", (unsigned long)max(gBest, gScore)); tinyText(64 - strlen(t) * 3, 17, (now - gOverAt > 700) ? t : "", W);
  }
  displayNow();
}

// ---------- Music: spinning record + title / artist / progress ("@J<state>|<pos s>|<dur s>|<vol>|<title>|<artist>|<toast>", "@J-") ----------
bool musicMode = false; char mState = 'c'; uint32_t mPos = 0, mDur = 0, mAt = 0; uint8_t mVol = 0;
char mTitle[48] = "", mArtist[32] = "", mToast[22] = "";

void parseMusic(char* p) {
  if (*p == '-') { musicMode = false; dirty = true; return; }
  char* f[7] = {p, 0, 0, 0, 0, 0, 0};
  for (uint8_t i = 1; i < 7; i++) { char* q = strchr(f[i - 1], '|'); if (!q) break; *q = 0; f[i] = q + 1; }
  char st = f[0][0];
  uint32_t np = f[1] ? atol(f[1]) : 0, nd = f[2] ? atol(f[2]) : 0;
  uint32_t cur = mPos + (mState == 'p' ? (millis() - mAt) / 1000 : 0);
  // keep our own ticking clock unless the Mac's time is really different (seek / new song / pause)
  bool keep = musicMode && st == mState && nd == mDur && (np + 1 >= cur && np <= cur + 1);
  mState = st;
  if (nd) mDur = nd;
  if (f[3]) mVol = atoi(f[3]);
  if (!keep) { mPos = np; mAt = millis(); }
  strncpy(mTitle, f[4] ? f[4] : "", 47); mTitle[47] = 0;
  strncpy(mArtist, f[5] ? f[5] : "", 31); mArtist[31] = 0;
  strncpy(mToast, f[6] ? f[6] : "", 21); mToast[21] = 0;
  musicMode = true; dirty = true;
}

void fmtTime(char* out, uint32_t s) { snprintf(out, 8, "%lu:%02lu", (unsigned long)(s / 60), (unsigned long)(s % 60)); }

const char MICRO_CH[] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ:/.-%+><?";
const uint16_t MICRO_FT[] PROGMEM = {31599,11415,29671,29647,23497,31183,31215,29330,31727,31695,11245,27566,14627,27502,31143,31140,14699,23533,29847,4714,23469,18727,24557,27501,11114,27556,11123,27565,14478,29842,23407,23402,23549,23213,23186,29351,1040,4772,2,448,21157,1488,17492,5393,29314};

// 3x5 caps font for dossier labels. Returns the width drawn.
int microText(int x, int y, const char* t, uint16_t c) {
  int x0 = x;
  for (uint8_t i = 0; t[i]; i++) {
    char ch = toupper(t[i]);
    const char* f = strchr(MICRO_CH, ch);
    if (ch != ' ' && f) {
      uint16_t v = pgm_read_word(&MICRO_FT[f - MICRO_CH]);
      for (uint8_t r = 0; r < 5; r++) for (uint8_t b = 0; b < 3; b++)
        if (v & (1 << ((4 - r) * 3 + (2 - b)))) oled.drawPixel(x + b, y + r, c);
    }
    x += 4;
  }
  return x - x0;
}

static inline uint32_t mhash(uint32_t a) { a ^= a >> 16; a *= 0x7feb352d; a ^= a >> 15; a *= 0x846ca68b; a ^= a >> 16; return a; }

// Music, simple: title, artist, one thin progress line, times + play state.
void renderMusic() {
  uint32_t now = millis();
  oled.clearDisplay();
  bool playing = mState == 'p';
  if (mState == 'c') {
    tinyText(0, 4, "Spotify is closed", W);
    tinyText(0, 20, "o = open and play", W);
    displayNow(); return;
  }
  const uint8_t cols = 21;
  char line[24]; uint8_t tl = strlen(mTitle);
  if (tl <= cols) { strncpy(line, mTitle, 23); line[23] = 0; }
  else {
    uint16_t span = tl + 4, off = (now / 280) % span;
    for (uint8_t i = 0; i < cols; i++) { uint16_t j = (off + i) % span; line[i] = j < tl ? mTitle[j] : ' '; }
    line[cols] = 0;
  }
  tinyText(0, 0, line, W);
  if (mToast[0]) { strncpy(line, mToast, cols); line[cols] = 0; }
  else { strncpy(line, mArtist, cols); line[cols] = 0; }
  tinyText(0, 10, line, W);

  uint32_t pos = mPos + (playing ? (now - mAt) / 1000 : 0);
  if (mDur && pos > mDur) pos = mDur;
  int k = mDur ? (int)((uint64_t)127 * pos / mDur) : 0;
  oled.drawFastHLine(0, 22, 128, W);
  oled.fillRect(0, 21, k, 3, W);
  char t1[8], t2[8]; fmtTime(t1, pos); fmtTime(t2, mDur);
  microText(0, 27, t1, W);
  microText(128 - strlen(t2) * 4, 27, t2, W);
  if (playing) { oled.fillRect(61, 26, 2, 6, W); oled.fillRect(65, 26, 2, 6, W); }
  else oled.fillTriangle(62, 26, 62, 31, 66, 28, W);
  displayNow();
}

// ---------- Widget cards ("@Q<kind>|...", "@Q-"): S = streak grid, P = store pulse ----------
bool cardMode = false; uint32_t cardAt = 0; char cardKind = 0; char cardF[8][72]; uint8_t cardFN = 0;
char cardGrid[100] = "";
void parseCard(char* p) {
  if (*p == '-') { cardMode = false; dirty = true; return; }
  char kind = *p;
  char* bar0 = strchr(p, '|');
  if (kind == 'V' && (cardKind != 'V' || !bar0 || strncmp(bar0 + 1, cardF[0], strlen(cardF[0])) || !cardF[0][0])) cardAt = millis();
  cardKind = *p++; if (*p == '|') p++;
  cardFN = 0;
  while (*p && cardFN < 8) {
    char* bar = strchr(p, '|'); uint8_t n = bar ? bar - p : strlen(p);
    if (cardKind == 'S' && cardFN == 4) { uint8_t m = n < 99 ? n : 99; memcpy(cardGrid, p, m); cardGrid[m] = 0; }
    else { uint8_t m = n < 71 ? n : 71; memcpy(cardF[cardFN], p, m); cardF[cardFN][m] = 0; }
    cardFN++;
    if (!bar) break; p = bar + 1;
  }
  cardMode = true; dirty = true;
}

// a 3x3 cell at 5 brightness levels, dithered like the green grid
void cell(int x, int y, uint8_t lv) {
  switch (lv) {
    case 0: oled.drawPixel(x + 1, y + 1, W); break;
    case 1: oled.drawPixel(x, y, W); oled.drawPixel(x + 2, y + 2, W); oled.drawPixel(x + 1, y + 1, W); break;
    case 2: for (uint8_t i = 0; i < 9; i += 2) oled.drawPixel(x + i % 3, y + i / 3, W); break;
    default: oled.fillRect(x, y, 3, 3, W); break;
  }
}

void renderCard() {
  uint32_t now = millis();
  oled.clearDisplay();
  if (cardKind == 'S') {
    // left: today's number big, label, streak.  right: weeks x 7 days, newest column on the right
    // fields: 0 big value, 1 label, 2 small value, 3 small label, 4 grid (3 hex per week, 2 bits per day Mon..Sun)
    oled.setTextSize(2); oled.setTextColor(W); oled.setCursor(1, 1); oled.print(cardF[0]); oled.setTextSize(1);
    microText(1, 19, cardF[1], W);
    microText(1, 26, cardF[2], W); microText(1 + strlen(cardF[2]) * 4 + 1, 26, cardF[3], W);
    uint8_t weeks = strlen(cardGrid) / 3; if (weeks > 26) weeks = 26;
    int x0 = 127 - weeks * 4 + 1;
    oled.drawFastVLine(x0 - 3, 0, 32, W);
    for (uint8_t w = 0; w < weeks; w++) {
      uint16_t v = (hexv(cardGrid[w * 3]) << 8) | (hexv(cardGrid[w * 3 + 1]) << 4) | hexv(cardGrid[w * 3 + 2]);
      for (uint8_t d = 0; d < 7; d++) {
        uint8_t lv = (v >> (d * 2)) & 3;
        bool last = w == weeks - 1;
        cell(x0 + w * 4, 3 + d * 4, lv);
        if (last && (now / 500) % 2 && d == (uint8_t)(cardF[5][0] - '0')) oled.drawRect(x0 + w * 4 - 1, 2 + d * 4, 5, 5, W);
      }
    }
  } else if (cardKind == 'V') {
    // a verse / quote, typed out, source bottom-right. fields: 0 text, 1 source
    char lines[4][22]; uint8_t n = 0, len = 0; lines[0][0] = 0; const char* q = cardF[0];
    while (*q && n < 4) {
      const char* w = q; while (*q && *q != ' ') q++;
      uint8_t wl = q - w;
      if (len && len + 1 + wl > 21) { n++; len = 0; if (n >= 4) break; lines[n][0] = 0; }
      if (len) lines[n][len++] = ' ';
      for (uint8_t i = 0; i < wl && len < 21; i++) lines[n][len++] = w[i];
      lines[n][len] = 0; while (*q == ' ') q++;
    }
    if (len || n == 0) n++;
    if (n > 3) n = 3;
    uint16_t shown = (now - cardAt) / 35;
    int y0 = n == 1 ? 8 : n == 2 ? 4 : 0;
    int cx = 0, cy = y0;
    for (uint8_t l = 0; l < n; l++) {
      uint8_t sl = strlen(lines[l]);
      int x0 = (128 - sl * 6) / 2;
      for (uint8_t i = 0; i < sl && shown; i++, shown--) { oled.drawChar(x0 + i * 6, y0 + l * 9, lines[l][i], W, W, 1); cx = x0 + (i + 1) * 6; cy = y0 + l * 9; }
    }
    if (shown == 0 && (now / 380) % 2) oled.fillRect(cx + 1, cy, 4, 7, W);
    else if (shown) { int sw = strlen(cardF[1]) * 4; oled.drawFastHLine(128 - sw - 8, 29, 5, W); microText(128 - sw, 27, cardF[1], W); }
  } else if (cardKind == 'H') {
    // habits: up to 5 rows "LBL,today,hex" (21 days, 2 bits/day oldest first: 0 none, 1 some, 2 goal met)
    const int GX = 15, DAYS = 21;
    oled.drawFastVLine(GX - 2, 0, 32, W);
    oled.drawFastVLine(GX + DAYS * 4, 0, 32, W);
    for (uint8_t r = 0; r < cardFN && r < 5; r++) {
      char* f = cardF[r]; char* c1 = strchr(f, ','); if (!c1) continue; *c1 = 0;
      char* c2 = strchr(c1 + 1, ','); if (!c2) { *c1 = ','; continue; } *c2 = 0;
      int y = r * 6 + 1;
      microText(0, y, f, W);
      const char* today = c1 + 1; const char* hx = c2 + 1; uint8_t hl = strlen(hx);
      for (uint8_t d = 0; d < DAYS; d++) {
        uint8_t bit = d * 2, nib = bit / 4;                       // hex string, most significant nibble last day? -> little-endian nibbles
        uint8_t lv = nib < hl ? (hexv(hx[nib]) >> (bit % 4)) & 3 : 0;
        int x = GX + d * 4;
        if (lv >= 2) oled.fillRect(x, y + 1, 3, 3, W);
        else if (lv == 1) { oled.drawPixel(x, y + 1, W); oled.drawPixel(x + 2, y + 1, W); oled.drawPixel(x + 1, y + 2, W); oled.drawPixel(x, y + 3, W); oled.drawPixel(x + 2, y + 3, W); }
        else oled.drawPixel(x + 1, y + 2, W);
        if (d == DAYS - 1 && (now / 500) % 2) oled.drawRect(x - 1, y, 5, 5, W);
      }
      microText(128 - strlen(today) * 4, y, today, W);
      *c1 = ','; *c2 = ',';
    }
  } else {
    // fields: 0 big (orders), 1 label, 2 money, 3 sub line, 4 alert count, 5 alert text, 6 clock
    microText(1, 1, "STORE PULSE", W);
    microText(127 - strlen(cardF[6]) * 4, 1, cardF[6], W);
    for (int x = 0; x < 128; x += 2) oled.drawPixel(x, 7, W);
    oled.setTextSize(2); oled.setTextColor(W); oled.setCursor(1, 10); oled.print(cardF[0]); oled.setTextSize(1);
    microText(1, 27, cardF[1], W);
    int mx = 34;
    oled.drawFastVLine(mx - 3, 9, 23, W);
    tinyText(mx, 10, cardF[2], W);
    microText(mx, 19, cardF[3], W);
    uint8_t alerts = atoi(cardF[4]);
    if (alerts) {
      bool on = (now / 400) % 2;
      oled.drawRoundRect(mx, 25, 128 - mx, 7, 2, W);
      if (on) oled.fillRoundRect(mx, 25, 128 - mx, 7, 2, W);
      char a[30]; snprintf(a, sizeof a, "! %d %s", alerts, cardF[5]);
      microText(mx + 3, 26, a, on ? B : W);
    } else microText(mx, 26, "+ ALL CLEAR", W);
  }
  displayNow();
}

// ---------- Offline mode: no Mac in reach -> her face + clock; LEFT+RIGHT = Clock / Timer / RUN, all local ----------
bool ntpStarted = false;
uint8_t offMode = 0;           // 0 home, 1 menu, 2 clock, 3 timer
uint8_t offSel = 0;
const char OFF_IDS[] = "1>=4@99999";  // focus, alarm, idle, clock, night stand (moon), games x5
const char* const OFF_NAMES[] = {"Focus", "Alarm", "Idle", "Clock", "Night stand", "RUN", "FLAP", "SNAKE", "PONG", "DODGE"};
const uint8_t OFF_N = 10;
uint32_t offBest = 0; uint32_t offBestG[5] = {0, 0, 0, 0, 0};
extern uint8_t localApp; void idleShow(); void gameStartId(uint8_t id, uint32_t best); void nightEnter(); extern uint32_t nsMorningAt;
uint16_t tMin = 5; bool tRun = false; uint32_t tEnd = 0, tLeft = 300; bool tRang = false;

bool haveTime() { return time(nullptr) > 1700000000; }
void localHM(char* out, bool secs) {
  time_t t = time(nullptr); struct tm* lt = localtime(&t);
  if (secs) snprintf(out, 9, "%02d:%02d:%02d", lt->tm_hour, lt->tm_min, lt->tm_sec);
  else snprintf(out, 6, "%02d:%02d", lt->tm_hour, lt->tm_min);
}

void offlineKey(char k) {
  if (offMode == 0) { if (k == 'M') { offMode = 1; } else homeHintAt = millis(); }
  else if (offMode == 1) {
    if (k == 'U') offSel = (offSel + OFF_N - 1) % OFF_N;
    else if (k == 'D') offSel = (offSel + 1) % OFF_N;
    else if (k == 'L' || k == 'M') offMode = 0;
    else if (k == 'C' || k == 'R') {
      if (offSel == 0) localApp = 1;
      else if (offSel == 1) localApp = 2;
      else if (offSel == 2) { localApp = 3; idleShow(); }
      else if (offSel == 3) offMode = 2;
      else if (offSel == 4) { localApp = 4; nightEnter(); nsMorningAt = 0; }
      else gameStartId(offSel - 5, offBestG[offSel - 5]);
    }
  } else if (offMode == 2) { if (k == 'L' || k == 'C' || k == 'M') offMode = 1; }
  else if (offMode == 3) {
    if (k == 'L' || k == 'M') offMode = 1;
    else if (!tRun && (k == 'U' || k == 'D')) { tMin = constrain((int)tMin + (k == 'D' ? 1 : -1), 1, 120); tLeft = tMin * 60; tRang = false; }
    else if (k == 'C') {
      if (tRun) { tLeft = (tEnd - millis()) / 1000; tRun = false; }
      else { if (tRang || !tLeft) { tLeft = tMin * 60; tRang = false; } tEnd = millis() + tLeft * 1000; tRun = true; }
    }
  }
  dirty = true;
}

void renderOffline() {
  uint32_t now = millis();
  if (offMode == 1) {                                   // reuse the big icon carousel
    menuN = OFF_N; memcpy(menuIds, OFF_IDS, OFF_N + 1); menuSel = offSel;
    strcpy(menuLabel, OFF_NAMES[offSel]); strcpy(menuStatus, "offline");
    renderMenu(); return;
  }
  oled.clearDisplay();
  char hm[10];
  if (offMode == 2) {                                   // big clock + date
    if (haveTime()) {
      localHM(hm, false);
      for (uint8_t i = 0; i < 5; i++) oled.drawChar(4 + i * 18, 0, hm[i], W, W, 3);
      time_t t = time(nullptr); struct tm* lt = localtime(&t);
      char d[20]; strftime(d, sizeof d, "%a %d %b  :%S", lt); tinyText(4, 25, d, W);
    } else { tinyText(4, 4, "No time yet:", W); tinyText(4, 16, "needs Wi-Fi once", W); }
  } else if (offMode == 3) {                            // countdown timer
    uint32_t left = tRun ? ((int32_t)(tEnd - now) > 0 ? (tEnd - now + 999) / 1000 : 0) : tLeft;
    if (tRun && left == 0) {
      tRun = false; tLeft = 0; tRang = true;
      parseSound("1568:150,0:80,1568:150,0:80,1568:150,0:300,1568:150,0:80,1568:150,0:80,1568:400");
      const uint16_t pat[10] = {300, 120, 300, 120, 300, 300, 300, 120, 300, 120};
      memcpy(patMs, pat, sizeof pat); patN = 10; patI = 0; patNext = now;
    }
    char t[8]; snprintf(t, sizeof t, "%02lu:%02lu", (unsigned long)(left / 60), (unsigned long)(left % 60));
    if (!(tRang && (now / 300) % 2)) for (uint8_t i = 0; i < 5; i++) oled.drawChar(4 + i * 18, 0, t[i], W, W, 3);
    tinyText(4, 25, tRun ? "o pause  <hold back" : (tRang ? "DONE  o again" : "</> min  o start"), W);
  } else {                                              // offline home: her face, the time, the link state
    static uint32_t blinkAt4 = 0, nextBlink4 = 0;
    if ((int32_t)(now - nextBlink4) >= 0) { blinkAt4 = now; nextBlink4 = now + 2600 + random(4000); }
    drawHead(6, 0, now - blinkAt4 > 140, 4, (now / 3000) % 3);
    if (now - homeHintAt < 1800 && homeHintAt) { tinyText(36, 4, "HOLD < + >", W); tinyText(36, 16, "FOR APPS", W); }
    else {
      tinyText(36, 0, "OFFLINE", W);
      if ((now / 380) % 2) oled.fillRect(78, 0, 5, 7, W);
      if (haveTime()) { localHM(hm, false); for (uint8_t i = 0; i < 5; i++) oled.drawChar(36 + i * 12, 9, hm[i], W, W, 2); }
      if (WiFi.status() == WL_CONNECTED) { char ip[22]; snprintf(ip, sizeof ip, "%s", WiFi.localIP().toString().c_str()); tinyText(36, 25, ip, W); }
      else if (WiFi.getMode() & WIFI_AP) tinyText(36, 25, "join DeckyPocket", W);
      else tinyText(36, 25, "no Wi-Fi", W);
    }
  }
  displayNow();
}


// ---------- Local apps: run on the Pocket itself, online or offline.  1 Focus, 2 Alarm, 3 Idle ----------
void emit(const char* line);
void send(char c);
uint8_t localApp = 0;
WiFiManager wm;

// button labels on the bottom row, right above the three buttons
void softLabels(const char* l, const char* m, const char* r) {
  oled.fillRect(0, 26, 128, 6, B);
  microText(0, 27, l, W);
  microText(64 - (int)strlen(m) * 2, 27, m, W);
  microText(128 - (int)strlen(r) * 4, 27, r, W);
}

// ---- Focus (Pomodoro) ----
uint8_t fState = 0;                  // 0 ready, 1 focus, 2 break
bool fPaused = false; uint32_t fEnd = 0, fLeftMs = 0, fLenMs = 0, fStopAsk = 0, fMsgAt = 0;
uint16_t fMin = 25; uint8_t fDone = 0, fRound = 0; char fMsg[16] = "";
uint32_t fRemain() {
  if (!fState) return fMin * 60000UL;
  if (fPaused) return fLeftMs;
  int32_t r = (int32_t)(fEnd - millis()); return r > 0 ? r : 0;
}
void feedFromEvent(const char* e);
void fEvent(const char* e) { char l[32]; snprintf(l, sizeof l, "@E%s", e); emit(l); feedFromEvent(e); }
void fStart(uint8_t st, uint16_t mins) {
  fState = st; fPaused = false; fLenMs = mins * 60000UL; fEnd = millis() + fLenMs; fStopAsk = 0;
  char e[16]; snprintf(e, sizeof e, "%s:%u", st == 1 ? "focus" : "break", mins); fEvent(e); dirty = true;
}
void fToReady(const char* msg) { fState = 0; fPaused = false; strncpy(fMsg, msg, 15); fMsg[15] = 0; fMsgAt = millis(); fEvent("idle"); dirty = true; }
void focusTick() {                    // keeps running even when you leave the app
  if (!fState || fPaused || (int32_t)(fEnd - millis()) > 0) return;
  if (fState == 1) {
    fDone++; fRound++; fEvent("done");
    parseSound("1047:120,0:60,1319:120,0:60,1568:300");
    const uint16_t pat[5] = {220, 110, 220, 110, 420}; memcpy(patMs, pat, sizeof pat); patN = 5; patI = 0; patNext = millis();
    fStart(2, fRound % 4 == 0 ? 15 : 5);
  } else {
    parseSound("1568:120,0:60,1319:120,0:60,1047:300");
    const uint16_t pat[3] = {300, 150, 300}; memcpy(patMs, pat, sizeof pat); patN = 3; patI = 0; patNext = millis();
    fToReady("BREAK OVER");
  }
}
void focusKey(char c) {
  if (!fState) {
    if (c == 'U') fMin = fMin > 5 ? fMin - 5 : 5;
    else if (c == 'D') fMin = fMin < 120 ? fMin + 5 : 120;
    else if (c == 'C') fStart(1, fMin);
  } else if (c == 'C') {
    if (fPaused) { fEnd = millis() + fLeftMs; fPaused = false; fEvent("resume"); }
    else { fLeftMs = fRemain(); fPaused = true; fEvent("pause"); }
  } else if (c == 'U') {                                     // STOP needs a second tap
    if (fStopAsk && millis() - fStopAsk < 2500) fToReady("STOPPED"); else fStopAsk = millis();
  } else if (c == 'D') {
    if (fState == 1) fStart(2, fRound % 4 == 3 ? 15 : 5); else fToReady("READY");
  }
  dirty = true;
}
void renderFocus() {
  uint32_t now = millis();
  oled.clearDisplay();
  uint32_t ms = fRemain(), sec = (ms + 999) / 1000;
  char t[8]; snprintf(t, sizeof t, "%02lu:%02lu", (unsigned long)(sec / 60), (unsigned long)(sec % 60));
  microText(0, 0, fState == 2 ? "BREAK" : "FOCUS", W);
  if (fPaused && (now / 400) % 2) microText(24, 0, "PAUSED", W);
  char d[12]; snprintf(d, sizeof d, "DONE %u", fDone); microText(128 - (int)strlen(d) * 4, 0, d, W);
  for (uint8_t i = 0; i < 4; i++) {                          // 4 rounds to a long break
    int x = 56 + i * 6;
    if (i < fRound % 4 || (fState == 1 && i == fRound % 4 && (now / 500) % 2)) oled.fillRect(x, 0, 4, 4, W);
    else oled.drawRect(x, 0, 4, 4, W);
  }
  for (uint8_t i = 0; i < 5; i++) oled.drawChar(34 + i * 12, 7, t[i], W, W, 2);
  if (fState) {
    int k = fLenMs ? (int)(120ULL * (fLenMs - ms) / fLenMs) : 0;
    oled.drawFastHLine(4, 24, 120, W); oled.fillRect(4, 23, k, 3, W);
  }
  if (!fState) {
    if (fMsg[0] && now - fMsgAt < 2500) softLabels("", fMsg, "");
    else softLabels("- 5 MIN", "START", "5 MIN +");
  } else softLabels((fStopAsk && now - fStopAsk < 2500) ? "STOP?" : "STOP", fPaused ? "RESUME" : "PAUSE", fState == 1 ? "BREAK" : "END");
  displayNow();
}

// ---- Alarm: 3 alarms saved on the board; ring even with no Mac ----
struct Alarm { uint8_t h, m, on; };
Alarm alarms[3] = {{6, 30, 0}, {7, 0, 0}, {8, 0, 0}};
uint8_t aSel = 0, aEdit = 0;          // edit: 0 view, 1 hour, 2 minute, 3 on/off
bool ringing = false; int8_t ringIdx = 0; uint32_t ringStart = 0, snoozeAt = 0; int16_t lastFiredMin = -1;
bool haveTime();
void alarmsSave() {
  EEPROM.write(0, 0xD3);
  for (uint8_t i = 0; i < 3; i++) { EEPROM.write(1 + i * 3, alarms[i].h); EEPROM.write(2 + i * 3, alarms[i].m); EEPROM.write(3 + i * 3, alarms[i].on); }
  EEPROM.commit();
}
void alarmsLoad() {
  if (EEPROM.read(0) != 0xD3) return;
  for (uint8_t i = 0; i < 3; i++) {
    alarms[i].h = EEPROM.read(1 + i * 3) % 24; alarms[i].m = EEPROM.read(2 + i * 3) % 60; alarms[i].on = EEPROM.read(3 + i * 3) == 1;
  }
}
extern uint8_t contrastNow; void setContrast(int v); extern uint32_t nsMorningAt;
void ringNow(int8_t i) { setContrast(255); ringing = true; ringIdx = i; ringStart = millis(); faceMode = 0; dirty = true; char e[12]; snprintf(e, sizeof e, "alarm:%d", i + 1); fEvent(e); }
void ringStop(bool snooze) {
  ringing = false; sndI = sndN; patI = patN; buzOff();
  snoozeAt = snooze ? millis() + 300000UL : 0; dirty = true;
  if (localApp == 4) {
    if (snooze) setContrast(1);
    else { nsMorningAt = millis(); setContrast(contrastNow); fEvent("morning"); }     // good morning: the Mac shows the brief
  } else setContrast(contrastNow);
}
void alarmTick() {
  uint32_t now = millis();
  if (ringing) {
    if (now - ringStart > 180000UL) { ringStop(true); return; }          // 3 min, no answer: snooze
    if (sndI >= sndN) parseSound("1568:120,0:70,1568:120,0:70,1568:120,0:350,2093:220,0:500");
    if (patI >= patN) { const uint16_t pat[3] = {260, 160, 260}; memcpy(patMs, pat, sizeof pat); patN = 3; patI = 0; patNext = now + 200; }
    return;
  }
  if (snoozeAt && (int32_t)(now - snoozeAt) >= 0) { snoozeAt = 0; ringNow(ringIdx); return; }
  static uint32_t lastChk = 0;
  if (now - lastChk < 1000) return;
  lastChk = now;
  if (!haveTime()) return;
  time_t t = time(nullptr); struct tm* lt = localtime(&t);
  int16_t mnow = lt->tm_hour * 60 + lt->tm_min;
  if (mnow == lastFiredMin) return;
  for (uint8_t i = 0; i < 3; i++)
    if (alarms[i].on && alarms[i].h == lt->tm_hour && alarms[i].m == lt->tm_min) { lastFiredMin = mnow; ringNow(i); return; }
}
void alarmKey(char c) {
  Alarm& a = alarms[aSel];
  if (aEdit == 0) { if (c == 'U') aSel = (aSel + 2) % 3; else if (c == 'D') aSel = (aSel + 1) % 3; else if (c == 'C') aEdit = 1; }
  else if (aEdit == 1) { if (c == 'U') a.h = (a.h + 23) % 24; else if (c == 'D') a.h = (a.h + 1) % 24; else if (c == 'C') aEdit = 2; }
  else if (aEdit == 2) {
    if (c == 'U') a.m = (a.m + 55) % 60; else if (c == 'D') a.m = (a.m + 5) % 60;
    else if (c == 'L') a.m = (a.m + 59) % 60; else if (c == 'R') a.m = (a.m + 1) % 60;      // hold = 1 minute
    else if (c == 'C') aEdit = 3;
  } else {
    if (c == 'U') a.on = 0; else if (c == 'D') a.on = 1;
    else if (c == 'C') { aEdit = 0; alarmsSave(); parseSound(a.on ? "1319:40,1760:60" : "880:60"); }
  }
  dirty = true;
}
void localHM(char* out, bool secs);
void renderAlarm() {
  uint32_t now = millis();
  oled.clearDisplay();
  Alarm& a = alarms[aSel];
  char h[12]; snprintf(h, sizeof h, "ALARM %u/3", aSel + 1); microText(0, 0, h, W);
  if (haveTime()) { char hm[6]; localHM(hm, false); microText(56, 0, hm, W); }
  bool blinkOn = (now / 300) % 2;
  const char* st = a.on ? "ON" : "OFF";
  if (!(aEdit == 3 && !blinkOn)) microText(128 - (int)strlen(st) * 4, 0, st, W);
  char t[6]; snprintf(t, sizeof t, "%02u:%02u", a.h, a.m);
  for (uint8_t i = 0; i < 5; i++) {
    bool hide = ((aEdit == 1 && i < 2) || (aEdit == 2 && i > 2)) && !blinkOn;
    if (!hide) oled.drawChar(34 + i * 12, 8, t[i], W, W, 2);
  }
  if (!a.on && aEdit == 0) for (int x = 34; x < 94; x += 3) oled.drawPixel(x, 24, W);   // dotted = off
  if (aEdit == 0) softLabels("< PREV", "EDIT", "NEXT >");
  else if (aEdit == 1) softLabels("- HOUR", "NEXT", "HOUR +");
  else if (aEdit == 2) softLabels("- 5", "NEXT", "5 +");
  else softLabels("OFF", "SAVE", "ON");
  displayNow();
}
void renderRing() {
  uint32_t now = millis();
  oled.clearDisplay();
  bool inv = (now / 350) % 2;
  if (inv) oled.fillRect(0, 0, 128, 25, W);
  uint16_t c = inv ? B : W;
  microText(2, 1, "ALARM", c);
  char t[6]; snprintf(t, sizeof t, "%02u:%02u", alarms[ringIdx].h, alarms[ringIdx].m);
  for (uint8_t i = 0; i < 5; i++) oled.drawChar(34 + i * 12, 7, t[i], c, c, 2);
  softLabels("SNOOZE", "HOLD = OFF", "SNOOZE");
  displayNow();
}

// ---- Idle on the board (works offline): short verses + quotes ----
const char* const VERSES[][2] = {
  {"I can do all things through Christ which strengtheneth me.", "PHIL 4:13"}, {"Be still, and know that I am God.", "PSALM 46:10"},
  {"The LORD is my shepherd; I shall not want.", "PSALM 23:1"}, {"Trust in the LORD with all thine heart.", "PROV 3:5"},
  {"In all thy ways acknowledge him.", "PROV 3:6"}, {"Be strong and of a good courage.", "JOSHUA 1:9"},
  {"Commit thy works unto the LORD.", "PROV 16:3"}, {"Whatsoever ye do, do it heartily, as to the Lord.", "COL 3:23"},
  {"The joy of the LORD is your strength.", "NEH 8:10"}, {"Faith without works is dead.", "JAMES 2:26"},
  {"Cast all your care upon him; for he careth for you.", "1 PETER 5:7"}, {"With God all things are possible.", "MATT 19:26"},
  {"Let us not be weary in well doing.", "GAL 6:9"}, {"The hand of the diligent maketh rich.", "PROV 10:4"},
  {"Pray without ceasing.", "1 THESS 5:17"}, {"Fear thou not; for I am with thee.", "ISAIAH 41:10"},
  {"Joy cometh in the morning.", "PSALM 30:5"}, {"Delight thyself also in the LORD.", "PSALM 37:4"},
  {"Seek ye first the kingdom of God.", "MATT 6:33"}, {"This is the day which the LORD hath made.", "PSALM 118:24"},
  {"Go to the ant, thou sluggard; consider her ways.", "PROV 6:6"}, {"Well done is better than well said.", "FRANKLIN"},
  {"It always seems impossible until it's done.", "MANDELA"}, {"The secret of getting ahead is getting started.", "MARK TWAIN"},
  {"The impediment to action advances action.", "MARCUS AURELIUS"}, {"Fortune favors the bold.", "VIRGIL"},
  {"Done is better than perfect.", "SANDBERG"}, {"You miss 100% of the shots you don't take.", "GRETZKY"},
  {"Hard work beats talent when talent doesn't work hard.", "TIM NOTKE"}, {"Discipline equals freedom.", "JOCKO WILLINK"},
  {"Stay hungry, stay foolish.", "STEVE JOBS"}, {"Focus on being productive instead of busy.", "TIM FERRISS"},
  {"Action is the foundational key to all success.", "PICASSO"}, {"Make it work, make it right, make it fast.", "KENT BECK"},
  {"Dream big. Start small. Act now.", "ROBIN SHARMA"}};
const uint8_t NVERSES = sizeof(VERSES) / sizeof(VERSES[0]);
uint8_t vI = 0; uint32_t vAt = 0, vTouched = 0;
void idleShow() {
  cardKind = 'V'; strncpy(cardF[0], VERSES[vI][0], 71); cardF[0][71] = 0; strncpy(cardF[1], VERSES[vI][1], 71); cardF[1][71] = 0;
  cardFN = 2; cardAt = vAt = millis(); dirty = true;
}
void idleKey(char c) {
  if (c == 'U') vI = (vI + NVERSES - 1) % NVERSES; else if (c == 'D' || c == 'C') vI = (vI + 1) % NVERSES; else return;
  vTouched = millis(); idleShow();
}




// ---- Personal: activity feed, owner's name, level from the Mac ----
struct FeedItem { char at[6]; char txt[30]; };
FeedItem feed[8]; uint8_t feedN = 0;
char ownerName[24] = ""; uint8_t xpLevel = 0; char xpTitle[14] = "";
bool haveTime(); void localHM(char* out, bool secs);
void feedAdd(const char* t) {
  if (feedN == 8) { memmove(feed, feed + 1, sizeof(FeedItem) * 7); feedN = 7; }
  if (haveTime()) localHM(feed[feedN].at, false); else strcpy(feed[feedN].at, "");
  strncpy(feed[feedN].txt, t, 29); feed[feedN].txt[29] = 0; feedN++;
}
void feedFromEvent(const char* e) {
  char t[30] = "";
  if (!strncmp(e, "focus:", 6)) snprintf(t, sizeof t, "Focus started, %s min", e + 6);
  else if (!strcmp(e, "done")) strcpy(t, "Focus session done");
  else if (!strncmp(e, "alarm:", 6)) strcpy(t, "Alarm rang");
  else if (!strcmp(e, "morning")) strcpy(t, "Woke up");
  else if (!strcmp(e, "quest")) strcpy(t, "Daily quest done");
  else if (!strncmp(e, "log:", 4)) {
    const char* k = e + 4;
    if (!strncmp(k, "water", 5)) strcpy(t, "Logged a glass of water");
    else if (!strncmp(k, "moved", 5)) strcpy(t, "Logged a move break");
    else if (!strncmp(k, "workouts", 8)) strcpy(t, "Logged a workout");
    else if (!strncmp(k, "pushups", 7)) strcpy(t, "Logged 10 push-ups");
    else if (!strncmp(k, "study", 5)) strcpy(t, "Logged 25 min of study");
  }
  if (t[0]) feedAdd(t);
}
void nameLoad() { if (EEPROM.read(440) == 0xC4) { for (uint8_t i = 0; i < 23; i++) ownerName[i] = EEPROM.read(441 + i); ownerName[23] = 0; } }
void nameSave(const char* n) {
  strncpy(ownerName, n, 23); ownerName[23] = 0;
  EEPROM.write(440, 0xC4); for (uint8_t i = 0; i < 23; i++) EEPROM.write(441 + i, ownerName[i]); EEPROM.commit();
}

// ---- Habits, stored on the Pocket (phone app + Mac Person app). EEPROM 400+ ----
const char* const HAB_KEYS[5] = {"water", "moved", "workouts", "pushups", "study"};
const uint16_t HAB_GOAL[5] = {8, 6, 1, 50, 50};
uint16_t hab[5] = {0, 0, 0, 0, 0}; uint16_t habDay = 0; uint8_t habHist[14];
const int HAB_ADDR = 400;
void habSave() {
  EEPROM.write(HAB_ADDR, 0xB7); EEPROM.put(HAB_ADDR + 1, habDay);
  for (uint8_t i = 0; i < 5; i++) EEPROM.put(HAB_ADDR + 3 + i * 2, hab[i]);
  for (uint8_t i = 0; i < 14; i++) EEPROM.write(HAB_ADDR + 13 + i, habHist[i]);
  EEPROM.commit();
}
void habLoad() {
  memset(habHist, 0, sizeof habHist);
  if (EEPROM.read(HAB_ADDR) != 0xB7) return;
  EEPROM.get(HAB_ADDR + 1, habDay);
  for (uint8_t i = 0; i < 5; i++) EEPROM.get(HAB_ADDR + 3 + i * 2, hab[i]);
  for (uint8_t i = 0; i < 14; i++) habHist[i] = EEPROM.read(HAB_ADDR + 13 + i) % 3;
  dqDone = EEPROM.read(HAB_ADDR + 27) == 1;
}
uint8_t habLevel() {                        // 2 all goals met, 1 something logged, 0 nothing
  bool all = true, any = false;
  for (uint8_t i = 0; i < 5; i++) { if (hab[i]) any = true; if (hab[i] < HAB_GOAL[i]) all = false; }
  return all ? 2 : any ? 1 : 0;
}

// ---- Daily quest: one random thing to do, picked by the date (the Mac uses the same list + rule) ----
const char* const DQ[] = {"Drink 2 glasses of water before noon", "Walk 15 minutes outside", "Do 30 squats", "Read 10 pages",
  "Call or text someone you love", "Pray or reflect for 5 minutes", "Clean your desk", "Learn one new word and use it",
  "Post one product on Instagram", "Reply to every unread customer message", "No sugar today", "Stretch for 5 minutes",
  "Write 3 things you're grateful for", "Do 20 push-ups", "Plan tomorrow in 3 lines", "Sleep before midnight",
  "Eat a fruit with every meal", "Take a 10-minute phone-free walk", "Ask a customer for a review", "Revise one past exam question",
  "Send one cold message for a business", "Tidy your phone home screen", "Hold a 1-minute plank", "Compliment someone sincerely",
  "Back up your files", "No soda today", "Watch one tutorial and take notes", "Write one idea for a new product",
  "Finish one task you've been avoiding", "Read one Bible chapter"};
const uint8_t NDQ = sizeof(DQ) / sizeof(DQ[0]);
bool dqDone = false;
const char* dqText() { return DQ[((uint32_t)habDay * 7919UL) % NDQ]; }
void dqSet(bool d) { dqDone = d; EEPROM.write(HAB_ADDR + 27, d ? 1 : 0); EEPROM.commit(); }

// ---- Sales summary from the Mac (for the phone's Sales Report) ----
char sMonName[3][10]; uint32_t sMonTot[3]; char sMonLev[3][32];
uint32_t sMonth = 0, sYear = 0, sToday = 0; int16_t sMonthPct = 0, sYearPct = 0; char sStoreN[2][12]; uint32_t sStoreV[2]; bool sHave = false;
void parseSales(char* p) {                     // "@DM<i>|<month>|<total>|<31 digits 0-4>"  or  "@DS|month|pct|year|pct|today|s1|v1|s2|v2"
  char* f[11] = {0}; uint8_t n = 0; f[n++] = p;
  while (n < 11) { char* q = strchr(f[n - 1], '|'); if (!q) break; *q = 0; f[n++] = q + 1; }
  if (p[0] == 'M' && n >= 4) {
    uint8_t i = p[1] - '0'; if (i > 2) return;
    strncpy(sMonName[i], f[1], 9); sMonName[i][9] = 0; sMonTot[i] = atol(f[2]); strncpy(sMonLev[i], f[3], 31); sMonLev[i][31] = 0;
  } else if (p[0] == 'S' && n >= 10) {
    sMonth = atol(f[1]); sMonthPct = atoi(f[2]); sYear = atol(f[3]); sYearPct = atoi(f[4]); sToday = atol(f[5]);
    strncpy(sStoreN[0], f[6], 11); sStoreN[0][11] = 0; sStoreV[0] = atol(f[7]);
    strncpy(sStoreN[1], f[8], 11); sStoreN[1][11] = 0; sStoreV[1] = atol(f[9]); sHave = true;
  }
}

bool haveTime();
void habRoll() {
  if (!haveTime()) return;
  time_t t = time(nullptr); struct tm* lt = localtime(&t);
  uint16_t key = (lt->tm_year % 100) * 400 + lt->tm_yday;
  if (key == habDay) return;
  if (habDay) {                              // close the old day into the 14-day strip (gaps count as empty)
    uint16_t gap = key > habDay ? min(14, key - habDay) : 1;
    for (uint16_t g = 0; g < gap; g++) { memmove(habHist, habHist + 1, 13); habHist[13] = g == 0 ? habLevel() : 0; }
  }
  memset(hab, 0, sizeof hab); habDay = key; habSave(); dqSet(false);
}
void fEvent(const char* e);
void habLog(uint8_t i, uint16_t n) {
  habRoll(); hab[i] += n; habSave();
  hapticStart(70000); parseSound("1319:30,1760:50");
  char e[28]; snprintf(e, sizeof e, "log:%s:%u", HAB_KEYS[i], n); fEvent(e);
}

// ---- Night stand (app 4): dim clock, she keeps watch, next alarm. Alarm stop = good morning ----
uint8_t contrastNow = 140; uint32_t nsWakeAt = 0, nsMorningAt = 0;
void setContrast(int v);
int8_t nextAlarm() {                       // index of the next alarm that's on, by time from now
  if (!haveTime()) { for (uint8_t i = 0; i < 3; i++) if (alarms[i].on) return i; return -1; }
  time_t t = time(nullptr); struct tm* lt = localtime(&t); int nowM = lt->tm_hour * 60 + lt->tm_min;
  int8_t best = -1; int bestD = 99999;
  for (uint8_t i = 0; i < 3; i++) if (alarms[i].on) { int d = (alarms[i].h * 60 + alarms[i].m - nowM + 1440) % 1440; if (d == 0) d = 1440; if (d < bestD) { bestD = d; best = i; } }
  return best;
}
void nightEnter() { setContrast(1); nsWakeAt = 0; }
void nightLeave() { setContrast(contrastNow); }
void nightKey(char c) { nsWakeAt = millis(); setContrast(48); dirty = true; }
void renderNight() {
  uint32_t now = millis();
  if (nsWakeAt && now - nsWakeAt > 6000) { nsWakeAt = 0; setContrast(1); }
  oled.clearDisplay();
  if (nsMorningAt && now - nsMorningAt < 8000) {                      // just woke up
    tinyText(16, 4, "GOOD MORNING", W); tinyText(10, 18, "brief on the Mac", W); displayNow(); return;
  }
  int sh = (now / 60000) % 3 - 1;                                     // drift a pixel each minute (OLED burn-in)
  char hm[6];
  if (haveTime()) localHM(hm, false); else strcpy(hm, "--:--");
  for (uint8_t i = 0; i < 5; i++) oled.drawChar(2 + sh + i * 18, 2, hm[i], W, W, 3);
  int8_t a = nextAlarm();
  char al[16];
  if (a >= 0) snprintf(al, sizeof al, "ALARM %02u:%02u", alarms[a].h, alarms[a].m); else strcpy(al, "NO ALARM SET");
  microText(4 + sh, 27, al, W);
  // her, keeping watch: slow blinks, eyes drift
  static uint32_t blinkAt = 0, nextB = 0;
  if ((int32_t)(now - nextB) >= 0) { blinkAt = now; nextB = now + 5000 + random(6000); }
  drawHead(104 + sh, 0, now - blinkAt > 220, 2 + 2 * sinf(now / 4000.0f), 1 + sinf(now / 5300.0f));
  if (nsWakeAt) {
    time_t t = time(nullptr); struct tm* lt = localtime(&t); char d[16]; strftime(d, sizeof d, "%a %d %b", lt);
    microText(60 + sh, 27, haveTime() ? d : "", W);
  }
  displayNow();
}

void localKey(char c) {
  if (c == 'H' || c == 'M') {                                   // hold middle = leave; LEFT+RIGHT = face
    if (localApp == 4) nightLeave();
    localApp = 0; dirty = true;
    if (waiting) offMode = c == 'H' ? 1 : 0; else send(c);
    return;
  }
  if (localApp == 1) focusKey(c); else if (localApp == 2) alarmKey(c); else if (localApp == 3) idleKey(c); else if (localApp == 4) nightKey(c);
}
void renderCard();
void renderLocal() {
  if (localApp == 1) renderFocus();
  else if (localApp == 2) renderAlarm();
  else if (localApp == 4) renderNight();
  else {
    uint32_t now = millis();
    if (now - vTouched > 45000 && now - vAt > 12000) { vI = (vI + 1 + random(NVERSES - 1)) % NVERSES; idleShow(); }
    renderCard();
  }
}

// ---- Wi-Fi: remember up to 3 networks (home + phone hotspot), join the strongest one in reach ----
struct Net { char ssid[33]; char pass[65]; };
Net nets[3]; uint8_t netN = 0;
const int NET_FLAG = 15, NET_ADDR = 16;
void netsSave() { EEPROM.write(NET_FLAG, 0xA5); EEPROM.write(NET_FLAG - 1, netN); for (uint8_t i = 0; i < 3; i++) EEPROM.put(NET_ADDR + i * sizeof(Net), nets[i]); EEPROM.commit(); }
void netsLoad() {
  if (EEPROM.read(NET_FLAG) != 0xA5) return;
  netN = min((int)EEPROM.read(NET_FLAG - 1), 3);
  for (uint8_t i = 0; i < netN; i++) { EEPROM.get(NET_ADDR + i * sizeof(Net), nets[i]); nets[i].ssid[32] = 0; nets[i].pass[64] = 0; }
}
void netAdd(const char* ss, const char* pw) {
  if (!ss || !ss[0]) return;
  Net out[3]; uint8_t k = 0;
  strncpy(out[0].ssid, ss, 32); out[0].ssid[32] = 0; strncpy(out[0].pass, pw ? pw : "", 64); out[0].pass[64] = 0; k = 1;
  for (uint8_t i = 0; i < netN && k < 3; i++) if (strcmp(nets[i].ssid, ss)) out[k++] = nets[i];
  memcpy(nets, out, sizeof out); netN = k; netsSave();
}

// ---------- Order card, Spotify-notification style ("@O<store>|<name>|<location>|<items>") ----------
uint32_t orderAt = 0, orderUntil = 0;
char oStore[12] = "", oName[22] = "", oLoc[42] = "", oItems[60] = "";
const uint32_t ORDER_MS = 15000;

void parseOrder(char* p) {
  char* f[4] = {p, 0, 0, 0};
  for (uint8_t i = 1; i < 4; i++) { char* q = strchr(f[i - 1], '|'); if (!q) break; *q = 0; f[i] = q + 1; }
  strncpy(oStore, f[0], 11); oStore[11] = 0;
  strncpy(oName, f[1] ? f[1] : "", 21); oName[21] = 0;
  strncpy(oLoc, f[2] ? f[2] : "", 41); oLoc[41] = 0;
  strncpy(oItems, f[3] ? f[3] : "", 59); oItems[59] = 0;
  orderAt = millis(); orderUntil = orderAt + ORDER_MS; dirty = true;
}
bool orderShowing() { return orderUntil && (int32_t)(orderUntil - millis()) > 0; }

void marquee(int x, int y, const char* t, uint8_t cols, uint32_t el) {
  uint8_t n = strlen(t); char line[22];
  if (n <= cols) { tinyText(x, y, t, W); return; }
  uint16_t span = n + 4, off = el < 1200 ? 0 : ((el - 1200) / 220) % span;     // hold, then scroll
  for (uint8_t i = 0; i < cols; i++) { uint16_t j = (off + i) % span; line[i] = j < n ? t[j] : ' '; }
  line[cols] = 0; tinyText(x, y, line, W);
}

void renderOrder() {
  uint32_t now = millis(), el = now - orderAt;
  oled.clearDisplay();
  int slide = el < 260 ? (int)((260 - el) * 128 / 260) : 0;       // slides in from the right
  // cover tile: a filled square with a bag + sparkle, like album art
  int cx = 1 + slide;
  oled.fillRoundRect(cx, 1, 29, 29, 4, W);
  int bx = cx + 14, by = 17;
  oled.fillRect(bx - 7, by - 4, 15, 12, B);
  oled.drawLine(bx - 3, by - 4, bx - 3, by - 8, B); oled.drawLine(bx + 3, by - 4, bx + 3, by - 8, B); oled.drawFastHLine(bx - 3, by - 9, 7, B);
  oled.fillRect(bx - 5, by - 2, 11, 8, W);
  oled.fillRect(bx - 1, by, 3, 3, B);
  if ((now / 250) % 2) { oled.drawPixel(cx + 4, cx >= 0 ? 4 : 4, B); oled.drawPixel(cx + 24, 5, B); }
  // text
  int X = 34 + slide;
  char top[22]; snprintf(top, sizeof top, "%s NEW ORDER", oStore);
  for (uint8_t i = 0; top[i]; i++) oled.drawChar(X + i * 6, 0, top[i], W, W, 1);
  marquee(X, 8, oName, 15, el);
  marquee(X, 16, oLoc, 15, el);
  marquee(X, 24, oItems, 15, el);
  // time-left bar along the bottom edge, like a track's progress
  int w = (int)((uint64_t)128 * (orderUntil - now) / ORDER_MS);
  oled.drawFastHLine(0, 31, w, W);
  displayNow();
}

// ---- UI rendering (Decky Pocket look; the Mac still just sends 4 text rows) ----
//  row starting '>'   -> selected item: rounded highlight that slides between rows
//  row starting 0x0E  -> big text (2x size) spanning this row and the next
//  row starting 0x0F  -> progress bar, followed by 0-100
//  row 0              -> header with a dotted underline
uint8_t scrollPos = 0, scrollCount = 0;
float selY = -1;
char lastHeader[21] = "";

void render() {
  if (ringing) { renderRing(); dirty = false; return; }                // an alarm beats everything
  if (wm.getConfigPortalActive() && WiFi.status() != WL_CONNECTED) {
    oled.clearDisplay(); tinyText(0, 0, "ADD WI-FI", W); tinyText(0, 10, "On your phone, join", W); tinyText(0, 20, "DeckyPocket", W);
    displayNow(); dirty = false; return;
  }
  if (orderShowing()) { renderOrder(); dirty = false; return; }       // shows over everything, even the lock
  if (orderUntil) { orderUntil = 0; }
  if (lockOn && locked) { renderLock(); dirty = false; return; }
  if (millis() - grantedAt < 700 && grantedAt) {
    oled.clearDisplay(); const char* t = "GRANTED"; for (uint8_t i = 0; i < 7; i++) oled.drawChar(22 + i * 12, 8, t[i], W, W, 2);
    scanlines(0, 128); displayNow(); dirty = true; return;
  }
  if (faceMode == 1) { renderFace(); dirty = false; return; }
  if (gameMode) { renderGame(); dirty = false; return; }
  if (localApp) { renderLocal(); dirty = false; return; }
  if (waiting) { renderOffline(); dirty = false; return; }
  if (homeMode) { renderHome(); dirty = false; return; }
  if (menuMode) { renderMenu(); return; }
  if (musicMode) { renderMusic(); dirty = false; return; }
  if (cardMode) { renderCard(); dirty = false; return; }
  oled.clearDisplay();
  int8_t target = -1;
  for (uint8_t r = 1; r < 4; r++) if (rows[r][0] == '>') target = r;
  bool newScreen = strncmp(lastHeader, rows[0], 20) != 0;
  if (newScreen) { memcpy(lastHeader, rows[0], 21); }
  if (target < 0) selY = -1;
  else if (selY < 0 || newScreen) selY = target * 8;
  else selY += (target * 8 - selY) * 0.5f;
  if (target >= 0 && fabs(target * 8 - selY) < 0.6f) selY = target * 8;
  bool animating = target >= 0 && selY != target * 8;

  drawText(X0, 0, rows[0], 20);
  for (int x = 0; x < 128; x += 2) oled.drawPixel(x, 7, W);
  if (target >= 0) oled.fillRoundRect(0, (int)(selY + 0.5f), scrollCount > 3 ? 124 : 128, 8, 3, W);

  for (uint8_t r = 1; r < 4; r++) {
    const char* t = rows[r];
    uint8_t c0 = (uint8_t)t[0];
    if (c0 == 0x0E) {                                   // big text, centred, 2 rows tall
      const char* big = t + 1; uint8_t n = strlen(big);
      while (n && big[n - 1] == ' ') n--;
      while (*big == ' ' && n) { big++; n--; }
      int w = n * 12, x = (128 - w) / 2;
      for (uint8_t i = 0; i < n; i++) oled.drawChar(x + i * 12, r * 8 + 1, big[i], W, W, 2);
      r++; continue;
    }
    if (c0 == 0x0F) {                                   // progress bar
      int v = constrain(atoi(t + 1), 0, 100);
      int y = r * 8 + 1;
      oled.drawRoundRect(2, y, 124, 6, 3, W);
      int w = (120 * v) / 100;
      if (w > 0) oled.fillRoundRect(4, y + 2, max(w, 2), 2, 1, W);
      continue;
    }
    for (uint8_t i = 0; i < 20 && t[i]; i++) {
      uint8_t c = (uint8_t)t[i];
      if (i == 0 && c == '>') continue;                // the pill replaces the arrow
      int x = X0 + i * 6, y = r * 8;
      if (c >= 1 && c <= 7) {
        for (uint8_t yy = 0; yy < 8; yy++) for (uint8_t xx = 0; xx < 5; xx++)
          if (glyph[c][yy] & (0x10 >> xx)) oled.drawPixel(x + xx, y + yy, SSD1306_INVERSE);
      } else if (c == 0xFF) oled.fillRect(x, y, 6, 8, SSD1306_INVERSE);
      else if (c > 32 && c < 127) oled.drawChar(x, y, c, SSD1306_INVERSE, SSD1306_INVERSE, 1);
    }
  }

  if (scrollCount > 3) {
    int track = 24, h = max(4, track * 3 / scrollCount);
    int y = 8 + (track - h) * scrollPos / max(1, scrollCount - 1);
    for (int yy = 8; yy < 32; yy += 2) oled.drawPixel(127, yy, W);
    oled.fillRect(126, y, 2, h, W);
  }
  if (faceMode == 2) {                                  // the little person keeps you company in the corner
    oled.fillRect(114, 9, 14, 23, B);
    uint32_t now = millis();
    if (faceMood == 'm') stick(121, 31, 'D', (now / 180) % 4, 1);
    else stick(121, 31, (now / 4000) % 3 == 0 ? 'V' : 'S', (now / 260) % 4, 1);
  }
  displayNow();
  dirty = animating;
}

void splash() {                                         // boot animation: wordmark wipes in
  for (int w = 0; w <= 128; w += 8) {
    oled.clearDisplay();
    const char* t = "DECKY";
    for (uint8_t i = 0; i < 5; i++) oled.drawChar(34 + i * 12, 2, t[i], W, W, 2);
    oled.fillRect(w, 0, 128 - w, 20, B);
    oled.drawFastHLine(0, 22, w, W);
    oled.display(); delay(18);
  }
  const char* sub = "pocket";
  for (uint8_t i = 0; i < 6; i++) oled.drawChar(46 + i * 6, 25, sub[i], W, W, 1);
  oled.display(); delay(450);
}

void waitScreen() {
  setRow(0, "    DECKY POCKET");
  setRow(1, "");
  setRow(2, "  waiting for Mac...");
  if (WiFi.status() == WL_CONNECTED) {
    setRow(3, ("  wifi " + WiFi.localIP().toString()).c_str());
  } else if (WiFi.getMode() & WIFI_AP) {
    setRow(1, " WiFi setup: on phone");
    setRow(3, "  join DeckyPocket");
  } else setRow(3, "  USB or WiFi");
}

// ---------- link ----------
char buf[128]; uint8_t blen = 0;      // serial line
char ubuf[128]; uint8_t ulen = 0;    // wifi line
uint32_t lastMac = 0;
bool waiting = true;

WiFiUDP udp;
const uint16_t UDP_PORT = 4210;
IPAddress peer; uint16_t peerPort = 0;
uint32_t lastPeerRx = 0;

void emit(const char* line) {
  Serial.println(line);
  if (WiFi.status() == WL_CONNECTED) {
    bool havePeer = peerPort && millis() - lastPeerRx < 10000;
    udp.beginPacket(havePeer ? peer : IPAddress(255, 255, 255, 255), havePeer ? peerPort : UDP_PORT);
    udp.write((const uint8_t*)line, strlen(line)); udp.write('\n');
    udp.endPacket();
  }
}
void send(char c) { char l[4] = {'@', 'K', c, 0}; emit(l); }
void offlineKey(char k);
void keyOut(char c) { if (localApp) localKey(c); else if (waiting) offlineKey(c); else send(c); }      // no Mac: the Pocket handles it

uint8_t hexv(char h) { return h <= '9' ? h - '0' : (h | 0x20) - 'a' + 10; }

void handleLine(char* buf, uint8_t blen) {
  buf[blen] = 0;
  if (blen < 2 || buf[0] != '@') return;
  lastMac = millis();
  if (waiting) { waiting = false; for (uint8_t r = 0; r < 4; r++) setRow(r, ""); }
  char t = buf[1];
  if (t == 'L' && blen >= 3 && buf[2] >= '0' && buf[2] <= '3') setRow(buf[2] - '0', buf + 3);
  else if (t == 'G' && blen >= 19 && buf[2] >= '1' && buf[2] <= '7') {
    uint8_t s = buf[2] - '0';
    for (uint8_t i = 0; i < 8; i++) glyph[s][i] = (hexv(buf[3 + i * 2]) << 4) | hexv(buf[4 + i * 2]);
    dirty = true;
  } else if (t == '?') {
    emit("@HELLO POCKET");
  } else if (t == 'S') {
    scrollPos = atoi(buf + 2); char* c = strchr(buf, ','); scrollCount = c ? atoi(c + 1) : 0; dirty = true;
  } else if (t == 'W') {                        // haptic pattern: on,off,on,...
    patN = 0; char* q = buf + 2;
    while (*q && patN < 10) { patMs[patN++] = constrain(atoi(q), 5, 1500); while (*q && *q != ',') q++; if (*q) q++; }
    uint32_t now = millis(); int32_t busy = (int32_t)(motorOffAt - now);
    patI = 0; patNext = (motorOn && busy > 0) ? motorOffAt + 45 : now;   // never merge into a running buzz
  } else if (t == 'V') {                        // low priority: never cut into a pattern or a button feel
    uint32_t ms = atoi(buf + 2); if (ms > 1500) ms = 1500;
    if (patI >= patN && !motorOn && millis() - lastPressMs > 250) hapticStart(ms * 1000);
  } else if (t == 'R') {                        // start RUN, best score follows
    gameStart(atol(buf + 2));
  } else if (t == 'I') {                        // daily quest done on the Mac
    if (!dqDone) dqSet(true);
  } else if (t == 'D') {                        // sales summary lines
    parseSales(buf + 2);
  } else if (t == 'M') {                        // the Mac's habit counts for today
    habRoll(); char* q = buf + 2; bool ch = false;
    for (uint8_t i = 0; i < 8 && *q; i++) {
      if (i == 7) { strncpy(xpTitle, q, 13); xpTitle[13] = 0; break; }
      uint16_t v = atoi(q);
      if (i == 6) xpLevel = v;
      if (i < 5 && v > hab[i]) { hab[i] = v; ch = true; }
      if (i == 5 && v > fDone) fDone = v;
      char* c = strchr(q, ','); if (!c) break; q = c + 1;
    }
    if (ch) habSave();
  } else if (t == 'X') {                        // open a board app: 1 focus[,done today], 2 alarm, 3 idle, 0 close
    uint8_t a = atoi(buf + 2); char* c = strchr(buf, ',');
    if (a == 1 && c) fDone = max((int)fDone, atoi(c + 1));
    if (a != localApp) {
      if (localApp == 4) nightLeave();
      localApp = a > 4 ? 0 : a; aEdit = 0;
      if (localApp == 3) idleShow();
      if (localApp == 4) { nightEnter(); nsMorningAt = 0; }
      dirty = true;
    }
  } else if (t == 'A') {                        // start game <id>,<best>
    uint8_t id = atoi(buf + 2); char* c = strchr(buf, ','); gameStartId(id > 4 ? 0 : id, c ? atol(c + 1) : 0);
  } else if (t == 'Y') {                        // lock now (Home > Lock)
    lockOn = true; locked = true; entN = 0; faceMode = 0; dirty = true;
    if (buf[2] != 'q') parseSound("1568:50,0:30,1047:90");
  } else if (t == 'Z') {                        // lock on/off from Settings
    lockOn = buf[2] == '1'; if (!lockOn) locked = false; dirty = true;
  } else if (t == 'B') {
    contrastNow = atoi(buf + 2);
    if (localApp != 4) setContrast(contrastNow);
  } else if (t == 'O') {
    parseOrder(buf + 2);
  } else if (t == 'J') {
    parseMusic(buf + 2);
  } else if (t == 'Q') {
    parseCard(buf + 2);
  } else if (t == 'N') {
    parseMenu(buf + 2);
  } else if (t == 'H') {
    parseHome(buf + 2);
  } else if (t == 'C') {
    clickOn = buf[2] == '1';
  } else if (t == 'T') {
    parseSound(buf + 2);
  } else if (t == 'F' && blen >= 3) {
    uint8_t mode = buf[2] - '0';
    if (mode > 2) return;
    if (mode && blen >= 4) faceMood = buf[3];
    if (mode && blen >= 10) {
      bool digits = true; for (uint8_t i = 4; i < 10; i++) if (buf[i] < '0' || buf[i] > '9') digits = false;
      if (digits) {
        uint32_t hh = (buf[4] - '0') * 10 + buf[5] - '0', mm = (buf[6] - '0') * 10 + buf[7] - '0', ss = (buf[8] - '0') * 10 + buf[9] - '0';
        clockBase = hh * 3600 + mm * 60 + ss; clockAt = millis(); clockSet = true;
      }
      strncpy(faceLabel, buf + 10, 15); faceLabel[15] = 0;
    } else if (mode) faceLabel[0] = 0;
    if (mode == 1 && faceMode != 1) { nextBlink = millis() + 600; lookX = lookY = 0; }
    faceMode = mode; dirty = true;
  }
}

void pollSerial() {
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n') { handleLine(buf, blen); blen = 0; }
    else if (c != '\r' && blen < 127) buf[blen++] = c;
  }
}

void pollUdp() {
  int n = udp.parsePacket();
  while (n > 0) {
    peer = udp.remoteIP(); peerPort = udp.remotePort(); lastPeerRx = millis();
    uint8_t pkt[256]; int len = udp.read(pkt, sizeof pkt);
    for (int i = 0; i < len; i++) {
      char c = pkt[i];
      if (c == '\n') { handleLine(ubuf, ulen); ulen = 0; }
      else if (c != '\r' && ulen < 127) ubuf[ulen++] = c;
    }
    n = udp.parsePacket();
  }
}

// ---------- buttons: key on release (tap) or at 0.5 s (hold) ----------
bool holdSent[3] = {false, false, false};
uint32_t upSince[3] = {0, 0, 0};

void pollButtons() {
  if (pressFlag && orderShowing()) {                                // a press just dismisses the order card
    pressFlag = false; orderUntil = 0; dirty = true;
    for (uint8_t b = 0; b < 3; b++) if (pressed[b]) skipRel[b] = true;
  }
  if (pressFlag) {
    pressFlag = false;
    if (ringing) { for (uint8_t b = 0; b < 3; b++) if (pressed[b]) skipRel[b] = false; }
    else if (gameMode && !(lockOn && locked)) {
      uint8_t pb = 1; uint32_t lt = 0;
      for (uint8_t b = 0; b < 3; b++) if (pressed[b] && pressedAt[b] >= lt) { lt = pressedAt[b]; pb = b; }
      gamePress(pb);
    }
    if (homeMode && !(lockOn && locked)) homeHintAt = millis();                // jump on press: no waiting for release
    if (faceMode == 1 && lockOn) {                                 // waking from the idle face: lock first
      locked = true; entN = 0;
      for (uint8_t b = 0; b < 3; b++) if (pressed[b]) skipRel[b] = true;   // the waking press isn't a digit
    }
    if (faceMode) { faceMode = 0; dirty = true; }                  // wake: show the screen now
    if (clickOn && sndI >= sndN && !sndOn) parseSound("1800:12");   // click (never cuts into a melody)
  }
  uint32_t now = millis();
  static bool chord = false, chordSent = false; static uint32_t chordAt = 0;
  bool lDown = digitalRead(BTN[0]) == LOW, rDown = digitalRead(BTN[2]) == LOW;
  if (lDown && rDown && pressed[0] && pressed[2]) {                  // LEFT + RIGHT together = apps
    if (!chord) { chord = true; chordSent = false; chordAt = now; holdSent[0] = holdSent[2] = true; }
    if (!chordSent && now - chordAt >= 350) {
      chordSent = true;
      if (!gameMode && !ringing && !(lockOn && locked)) { hapticStart(HOLD_US); homeHintAt = 0; keyOut('M'); }
    }
  } else if (!lDown && !rDown) chord = false;
  for (uint8_t b = 0; b < 3; b++) {
    bool down = digitalRead(BTN[b]) == LOW;
    if (down) {
      upSince[b] = 0;
      if (pressed[b] && !holdSent[b] && now - pressedAt[b] >= HOLD_MS) {
        holdSent[b] = true; hapticStart(HOLD_US);
        if (skipRel[b]) {}
        else if (ringing) ringStop(b != 1);
        else if (gameMode) { if (b == 1) gameQuit(); }
        else if (lockOn && locked) lockDigit(b);
        else keyOut(HOLD_KEY[b]);
      }
    } else {
      if (!upSince[b]) upSince[b] = now;
      if (!armed[b] && now - upSince[b] > 30) {
        if (skipRel[b]) skipRel[b] = false;
        else if (gameMode) {}
        else if (pressed[b] && !holdSent[b]) { if (ringing) ringStop(true); else if (lockOn && locked) lockDigit(b); else keyOut(TAP_KEY[b]); }
        pressed[b] = false; holdSent[b] = false; armed[b] = true;
      }
    }
  }
}

void setup() {
  pinMode(15, OUTPUT); digitalWrite(15, LOW);
  pinMode(BUZ, OUTPUT); digitalWrite(BUZ, BUZ_ACTIVE_LOW ? HIGH : LOW);
  for (uint8_t b = 0; b < 3; b++) pinMode(BTN[b], INPUT_PULLUP);
  Serial.begin(9600);
  Wire.begin(4, 5);
  oled.begin(SSD1306_SWITCHCAPVCC, 0x3C);
  Wire.setClock(400000);
  oled.setTextWrap(false);
  randomSeed(micros());
  attachInterrupt(digitalPinToInterrupt(BTN[0]), isr0, FALLING);
  attachInterrupt(digitalPinToInterrupt(BTN[1]), isr1, FALLING);
  attachInterrupt(digitalPinToInterrupt(BTN[2]), isr2, FALLING);
  splash();
  parseSound("880:60,0:30,1319:90");                     // hello chime (played by the loop)
  hapticStart(80000);                                    // hello buzz
  waitScreen(); render();
  Serial.println();
  Serial.println("@HELLO POCKET");

  EEPROM.begin(512);
  alarmsLoad(); netsLoad(); habLoad(); nameLoad();
  WiFi.mode(WIFI_STA);
  WiFi.setSleepMode(WIFI_NONE_SLEEP);          // no radio naps = no input lag
  WiFi.setAutoReconnect(true);
  { String cs = WiFi.SSID(), cp = WiFi.psk(); if (cs.length() && !netN) netAdd(cs.c_str(), cp.c_str()); }   // keep the home network
  wm.setConfigPortalBlocking(false);
  wm.setConfigPortalTimeout(0);
  wm.setSaveConfigCallback([]() { netAdd(wm.getWiFiSSID().c_str(), wm.getWiFiPass().c_str()); });
  if (netN) WiFi.begin(nets[0].ssid, nets[0].pass); else wm.autoConnect("DeckyPocket");
  udp.begin(UDP_PORT);

  ArduinoOTA.setHostname("decky-pocket");
  ArduinoOTA.setPassword(OTA_PASSWORD);
  ArduinoOTA.onStart([]() {
    GPOC = (1 << 15); buzOff(); faceMode = 0;
    for (uint8_t r = 0; r < 4; r++) setRow(r, "");
    setRow(1, "   Updating over");
    setRow(2, "   WiFi... keep on");
    render();
  });
  ArduinoOTA.onProgress([](unsigned int done, unsigned int total) {
    static uint8_t last = 255; uint8_t pct = done * 100 / total;
    if (pct / 10 != last) { last = pct / 10; char l[21]; snprintf(l, sizeof l, "   %3u%%", pct); setRow(3, l); render(); }
  });
  ArduinoOTA.begin();
  webSetup();
}


// ---------- Phone app: the Pocket is the server (http://decky.local) ----------
ESP8266WebServer web(80);
extern bool waiting;
void jsonState() {
  habRoll();
  String j; j.reserve(1600);
  char hm[6] = "--:--"; if (haveTime()) localHM(hm, false);
  j += "{\"time\":\""; j += hm; j += "\",\"mac\":"; j += waiting ? "false" : "true";
  j += ",\"ssid\":\""; j += WiFi.SSID(); j += "\",\"ip\":\""; j += WiFi.localIP().toString(); j += "\"";
  j += ",\"rssi\":"; j += WiFi.RSSI();
  j += ",\"habits\":{"; for (uint8_t i = 0; i < 5; i++) { if (i) j += ","; j += "\""; j += HAB_KEYS[i]; j += "\":"; j += hab[i]; } j += "}";
  j += ",\"goals\":{"; for (uint8_t i = 0; i < 5; i++) { if (i) j += ","; j += "\""; j += HAB_KEYS[i]; j += "\":"; j += HAB_GOAL[i]; } j += "}";
  j += ",\"days\":["; for (uint8_t i = 1; i < 14; i++) { j += habHist[i]; j += ","; } j += habLevel(); j += "]";
  j += ",\"focus\":{\"state\":"; j += fState; j += ",\"remain\":"; j += (fRemain() + 999) / 1000; j += ",\"min\":"; j += fMin;
  j += ",\"paused\":"; j += fPaused ? "true" : "false"; j += ",\"done\":"; j += fDone; j += ",\"round\":"; j += fRound; j += "}";
  j += ",\"alarms\":["; for (uint8_t i = 0; i < 3; i++) { if (i) j += ","; j += "{\"h\":"; j += alarms[i].h; j += ",\"m\":"; j += alarms[i].m; j += ",\"on\":"; j += alarms[i].on; j += "}"; } j += "]";
  j += ",\"night\":"; j += localApp == 4 ? "true" : "false";
  j += ",\"name\":\""; j += ownerName; j += "\",\"level\":"; j += xpLevel; j += ",\"title\":\""; j += xpTitle; j += "\",\"locked\":"; j += (lockOn && locked) ? "true" : "false";
  j += ",\"feed\":["; for (int i = feedN - 1; i >= 0; i--) { j += "{\"at\":\""; j += feed[i].at; j += "\",\"t\":\""; j += feed[i].txt; j += "\"}"; if (i) j += ","; } j += "]";
  j += ",\"quest\":{\"text\":\""; j += dqText(); j += "\",\"done\":"; j += dqDone ? "true" : "false"; j += "}";
  if (sHave) {
    j += ",\"sales\":{\"month\":"; j += sMonth; j += ",\"mpct\":"; j += sMonthPct; j += ",\"year\":"; j += sYear; j += ",\"ypct\":"; j += sYearPct;
    j += ",\"today\":"; j += sToday; j += ",\"months\":[";
    for (uint8_t i = 0; i < 3; i++) { if (i) j += ","; j += "{\"n\":\""; j += sMonName[i]; j += "\",\"t\":"; j += sMonTot[i]; j += ",\"d\":\""; j += sMonLev[i]; j += "\"}"; }
    j += "],\"stores\":[";
    for (uint8_t i = 0; i < 2; i++) { if (i) j += ","; j += "{\"n\":\""; j += sStoreN[i]; j += "\",\"v\":"; j += sStoreV[i]; j += "}"; }
    j += "]}";
  }
  j += "}";
  web.sendHeader("Cache-Control", "no-store");
  web.send(200, "application/json", j);
}
void webSetup() {
  web.on("/", []() { web.send_P(200, "text/html", WEBAPP); });
  web.on("/manifest.json", []() { web.send_P(200, "application/manifest+json", MANIFEST); });
  web.on("/api/state", jsonState);
  web.on("/api/log", []() {
    String h = web.arg("h");
    for (uint8_t i = 0; i < 5; i++) if (h == HAB_KEYS[i]) habLog(i, i == 3 ? 10 : i == 4 ? 25 : 1);
    dirty = true; jsonState();
  });
  web.on("/api/focus", []() {
    String a = web.arg("a"); int m = web.arg("min").toInt();
    if (m >= 5 && m <= 120) fMin = m;
    if (a == "start" && !fState) fStart(1, fMin);
    else if (a == "pause" && fState && !fPaused) focusKey('C');
    else if (a == "resume" && fState && fPaused) focusKey('C');
    else if (a == "stop" && fState) fToReady("STOPPED");
    else if (a == "skip" && fState) focusKey('D');
    dirty = true; jsonState();
  });
  web.on("/api/alarm", []() {
    int i = web.arg("i").toInt();
    if (i >= 0 && i < 3) { alarms[i].h = web.arg("h").toInt() % 24; alarms[i].m = web.arg("m").toInt() % 60; alarms[i].on = web.arg("on").toInt() ? 1 : 0; alarmsSave(); }
    dirty = true; jsonState();
  });
  web.on("/api/night", []() {
    bool on = web.arg("on").toInt();
    if (on && localApp != 4) { localApp = 4; nightEnter(); nsMorningAt = 0; }
    else if (!on && localApp == 4) { nightLeave(); localApp = 0; }
    dirty = true; jsonState();
  });
  web.on("/api/screen", []() {                 // the OLED framebuffer, 512 bytes (SSD1306 page layout)
    web.sendHeader("Cache-Control", "no-store");
    web.send(200, "application/octet-stream", (const char*)oled.getBuffer(), 512);
  });
  web.on("/api/press", []() {                  // press a real button from the phone: U C D tap, L H R hold
    char c = web.arg("k").length() ? web.arg("k")[0] : 0;
    if (!strchr("UCDLHR", c) || !c) { web.send(400, "application/json", "{\"ok\":false}"); return; }
    if (ringing) ringStop(c != 'H');
    else if (lockOn && locked) { web.send(423, "application/json", "{\"locked\":true}"); return; }
    else if (gameMode) { if (c == 'H') gameQuit(); else gamePress(c == 'U' || c == 'L' ? 0 : c == 'D' || c == 'R' ? 2 : 1); }
    else { hapticStart(25000); keyOut(c); }
    dirty = true; web.send(200, "application/json", "{\"ok\":true}");
  });
  web.on("/api/name", []() { nameSave(web.arg("n").c_str()); jsonState(); });
  web.on("/api/quest", []() {
    habRoll(); if (!dqDone) { dqSet(true); fEvent("quest"); hapticStart(90000); parseSound("1319:40,1760:40,2093:80"); }
    jsonState();
  });
  web.on("/api/buzz", []() {
    parseSound("1568:120,0:80,2093:160,0:80,1568:120,0:80,2093:160");
    const uint16_t pat[5] = {300, 150, 300, 150, 500}; memcpy(patMs, pat, sizeof pat); patN = 5; patI = 0; patNext = millis();
    jsonState();
  });
  web.begin();
  MDNS.begin("decky");
  MDNS.addService("http", "tcp", 80);
}

void netService() {
  static uint32_t lostAt = 0, lastScan = 0; static bool scanning = false;
  if (WiFi.status() == WL_CONNECTED) { lostAt = 0; return; }
  if (wm.getConfigPortalActive() || !netN) return;
  uint32_t now = millis();
  if (!lostAt) lostAt = now;
  if (scanning) {
    int n = WiFi.scanComplete();
    if (n == WIFI_SCAN_RUNNING) return;
    scanning = false;
    int best = -1, bestR = -1000;
    for (int i = 0; i < n; i++) for (uint8_t j = 0; j < netN; j++)
      if (WiFi.SSID(i) == nets[j].ssid && WiFi.RSSI(i) > bestR) { bestR = WiFi.RSSI(i); best = j; }
    WiFi.scanDelete();
    if (best >= 0) WiFi.begin(nets[best].ssid, nets[best].pass);
    return;
  }
  if (now - lostAt > 8000 && now - lastScan > 20000) { lastScan = now; WiFi.scanNetworks(true); scanning = true; }
}

void loop() {
  hapticService();
  pollSerial();
  pollButtons();
  playPattern();
  playSound();
  hapticService();
  uint32_t now = millis();
  if (!waiting && now - lastMac > 7000 && !gameMode) { waiting = true; faceMode = 0; homeMode = menuMode = musicMode = cardMode = false; offMode = 0; waitScreen(); }
  if (!ntpStarted && WiFi.status() == WL_CONNECTED) { configTime(3 * 3600, 0, "pool.ntp.org", "time.google.com"); ntpStarted = true; }
  focusTick(); alarmTick(); netService();
  web.handleClient(); MDNS.update();
  { static uint32_t hr = 0; if (now - hr > 10000) { hr = now; habRoll(); } }
  if (ringing || localApp) { static uint32_t la = 0; if (now - la > 150) { la = now; dirty = true; } }
  static uint32_t lastHello = 0;
  wm.process();
  ArduinoOTA.handle();
  pollUdp();
  hapticService();
  if (waiting && now - lastHello > 3000) { lastHello = now; emit("@HELLO POCKET"); waitScreen(); }
  static uint32_t lastAlive = 0;
  if (now - lastAlive > 4000) { lastAlive = now; emit("@A"); }
  static uint32_t bothSince = 0;
  if (digitalRead(BTN[0]) == LOW && digitalRead(BTN[1]) == LOW && digitalRead(BTN[2]) == LOW) {
    if (!bothSince) bothSince = now;
    static bool portalAsked = false;
    if (now - bothSince > 12000) {                       // 12 s: forget every network
      netN = 0; netsSave(); hapticStart(400000); wm.resetSettings(); delay(500); ESP.restart();
    } else if (now - bothSince > 5000 && !portalAsked) { // 5 s: add a network (old ones are kept)
      portalAsked = true; hapticStart(300000);
      if (wm.getConfigPortalActive()) wm.stopConfigPortal(); else wm.startConfigPortal("DeckyPocket");
      dirty = true;
    }
    if (now - bothSince < 200) portalAsked = false;
  } else bothSince = 0;
  static uint32_t lastAnim = 0;
  if (gameMode) gameStep();
  if ((faceMode || homeMode || menuMode || musicMode || cardMode || waiting || orderUntil || (lockOn && locked)) && now - lastAnim > (faceMode == 1 ? 70 : 120)) { lastAnim = now; dirty = true; }
  if (lockOn && locked && alarmUntil && (int32_t)(alarmUntil - now) > 0 && sndI >= sndN && now - deniedAt > 1200) alarmBurst();   // keeps going
  static uint32_t lastDraw = 0;
  if (dirty && now - lastDraw > 14) { lastDraw = now; render(); }
}
