/*
  Decky Pocket - hardware test (ESP8266 NodeMCU LoLin V3)

  Finds the wiring on its own, so signal wires can land on any of the
  candidate pins:
    1. Tries every pin pair as SDA/SCL until the OLED answers (0x3C/0x3D).
    2. Asks you to press LEFT, MIDDLE, RIGHT and learns which pin each is.
    3. Saves the map to flash, then runs a live test screen + motor buzz.

  Power wires (3V3, GND) are NOT auto-detected - those must be right.
  Motor IN is expected on D8 (GPIO15).

  Re-learn buttons: hold all three buttons for 2 s.
  Serial monitor: 115200 baud, prints everything it finds.
*/
#include <Wire.h>
#include <EEPROM.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

Adafruit_SSD1306 oled(128, 32, &Wire, -1);

// candidate signal pins: D1 D2 D3 D4 D5 D6 D7
const uint8_t CAND[] = {5, 4, 0, 2, 14, 12, 13};
const char*   CNAME[] = {"D1", "D2", "D3", "D4", "D5", "D6", "D7"};
const uint8_t NC = sizeof(CAND);
const uint8_t MOTOR = 15;   // D8

struct Map { uint16_t magic; uint8_t sda, scl, addr, btn[3]; };
const uint16_t MAGIC = 0xDEC1;
Map m;

const char* pinName(uint8_t g) {
  for (uint8_t i = 0; i < NC; i++) if (CAND[i] == g) return CNAME[i];
  return "?";
}

void buzz(uint16_t ms) { digitalWrite(MOTOR, HIGH); delay(ms); digitalWrite(MOTOR, LOW); }

bool probe(uint8_t sda, uint8_t scl, uint8_t &addr) {
  Wire.begin(sda, scl);
  Wire.setClock(100000);
  for (uint8_t a : {0x3C, 0x3D}) {
    Wire.beginTransmission(a);
    if (Wire.endTransmission() == 0) { addr = a; return true; }
  }
  return false;
}

bool findOled() {
  for (uint8_t i = 0; i < NC; i++)
    for (uint8_t j = 0; j < NC; j++) {
      if (i == j) continue;
      uint8_t a;
      if (CAND[i] == 0 || CAND[i] == 2) continue;   // keep boot pins off SDA
      if (probe(CAND[i], CAND[j], a)) {
        m.sda = CAND[i]; m.scl = CAND[j]; m.addr = a;
        Serial.printf("OLED found: SDA=%s SCL=%s addr=0x%02X\n", CNAME[i], CNAME[j], a);
        return true;
      }
      yield();
    }
  return false;
}

void show(const char* l1, const char* l2 = "", const char* l3 = "", const char* l4 = "") {
  oled.clearDisplay();
  oled.setTextSize(1); oled.setTextColor(SSD1306_WHITE);
  oled.setCursor(0, 0);  oled.print(l1);
  oled.setCursor(0, 8);  oled.print(l2);
  oled.setCursor(0, 16); oled.print(l3);
  oled.setCursor(0, 24); oled.print(l4);
  oled.display();
}

bool isSignalFree(uint8_t g) { return g != m.sda && g != m.scl; }

// wait for exactly one free pin to go LOW, return it (debounced, waits for release)
uint8_t waitPress(const uint8_t* exclude, uint8_t nex) {
  for (;;) {
    for (uint8_t i = 0; i < NC; i++) {
      uint8_t g = CAND[i];
      if (!isSignalFree(g)) continue;
      bool skip = false;
      for (uint8_t k = 0; k < nex; k++) if (exclude[k] == g) skip = true;
      if (skip) continue;
      if (digitalRead(g) == LOW) {
        delay(30);
        if (digitalRead(g) == LOW) {
          buzz(100);
          while (digitalRead(g) == LOW) delay(5);
          delay(30);
          return g;
        }
      }
    }
    delay(5);
  }
}

void learnButtons() {
  memset(m.btn, 0xFF, 3);
  for (uint8_t i = 0; i < NC; i++) if (isSignalFree(CAND[i])) pinMode(CAND[i], INPUT_PULLUP);
  delay(20);
  // warn about pins stuck low (short to GND or button held)
  for (uint8_t i = 0; i < NC; i++)
    if (isSignalFree(CAND[i]) && digitalRead(CAND[i]) == LOW)
      Serial.printf("warning: %s reads LOW at rest (shorted to GND?)\n", CNAME[i]);

  const char* names[3] = {"LEFT  <", "MIDDLE o", "RIGHT >"};
  for (uint8_t b = 0; b < 3; b++) {
    char l2[22]; snprintf(l2, sizeof l2, "Press %s", names[b]);
    show("Button setup", l2, "", b ? "(one at a time)" : "");
    m.btn[b] = waitPress(m.btn, b);
    Serial.printf("%s = %s\n", names[b], pinName(m.btn[b]));
  }
}

void save() { m.magic = MAGIC; EEPROM.put(0, m); EEPROM.commit(); }

void setup() {
  pinMode(MOTOR, OUTPUT); digitalWrite(MOTOR, LOW);
  Serial.begin(115200); delay(200);
  Serial.println("\n\nDecky Pocket test");
  EEPROM.begin(64);
  EEPROM.get(0, m);
  bool haveMap = (m.magic == MAGIC);

  bool ok = false;
  if (haveMap) { uint8_t a; ok = probe(m.sda, m.scl, a); if (ok) m.addr = a; }
  if (!ok) { haveMap = false; ok = findOled(); }
  if (!ok) {
    Serial.println("NO OLED FOUND. Check OLED 3V3/GND wires first, then SDA/SCL.");
    for (;;) { buzz(80); delay(150); buzz(80); delay(2000); }   // double buzz = no screen
  }
  Wire.begin(m.sda, m.scl);
  oled.begin(SSD1306_SWITCHCAPVCC, m.addr);
  Wire.setClock(400000);
  oled.cp437(true);

  char l2[22]; snprintf(l2, sizeof l2, "SDA %s  SCL %s", pinName(m.sda), pinName(m.scl));
  show("Screen OK", l2); buzz(150); delay(1200);

  if (!haveMap) { learnButtons(); save(); }
  for (uint8_t b = 0; b < 3; b++) pinMode(m.btn[b], INPUT_PULLUP);
  hapticsBegin();
  Serial.printf("MAP sda=%s scl=%s L=%s M=%s R=%s\n", pinName(m.sda), pinName(m.scl),
                pinName(m.btn[0]), pinName(m.btn[1]), pinName(m.btn[2]));
}

// ---- instant haptics (motor on D8 = GPIO15) ----
// The press is caught by a pin interrupt and the motor starts inside it (<10 us),
// so nothing in loop() (screen refresh, Wi-Fi later) can delay the tap.
// Hardware timer1 stops the motor, so the pulse length is exact too.
const uint16_t HAPTIC_TAP_US  = 45000;   // crisp click
const uint16_t HAPTIC_HOLD_US = 160000;  // firmer thump when a press becomes a hold
const uint16_t HOLD_MS = 500;

volatile bool armed[3] = {true, true, true};   // re-armed in loop() after a clean release
volatile bool pressed[3] = {false, false, false};
volatile uint32_t pressedAt[3] = {0, 0, 0};

void IRAM_ATTR motorOffISR() { GPOC = (1 << 15); }
void IRAM_ATTR hapticStart(uint32_t us) {
  GPOS = (1 << 15);                       // motor on, directly in the register
  timer1_write(us * 5);                   // 80 MHz / 16 = 5 ticks per us
}
void IRAM_ATTR onButton(uint8_t b) {
  if (!armed[b] || GPIP(m.btn[b])) return;   // ignore bounces / release noise
  armed[b] = false;
  hapticStart(HAPTIC_TAP_US);
  pressed[b] = true; pressedAt[b] = millis();
}
void IRAM_ATTR isr0() { onButton(0); }
void IRAM_ATTR isr1() { onButton(1); }
void IRAM_ATTR isr2() { onButton(2); }

void hapticsBegin() {
  timer1_attachInterrupt(motorOffISR);
  timer1_enable(TIM_DIV16, TIM_EDGE, TIM_SINGLE);
  attachInterrupt(digitalPinToInterrupt(m.btn[0]), isr0, FALLING);
  attachInterrupt(digitalPinToInterrupt(m.btn[1]), isr1, FALLING);
  attachInterrupt(digitalPinToInterrupt(m.btn[2]), isr2, FALLING);
}

uint32_t allHeld = 0;
void loop() {
  bool p[3];
  for (uint8_t b = 0; b < 3; b++) p[b] = digitalRead(m.btn[b]) == LOW;

  if (p[0] && p[1] && p[2]) {
    if (!allHeld) allHeld = millis();
    if (millis() - allHeld > 2000) {
      show("Re-learning...", "release buttons");
      while (digitalRead(m.btn[0]) == LOW || digitalRead(m.btn[1]) == LOW || digitalRead(m.btn[2]) == LOW) delay(5);
      for (uint8_t b = 0; b < 3; b++) detachInterrupt(digitalPinToInterrupt(m.btn[b]));
      learnButtons(); save();
      for (uint8_t b = 0; b < 3; b++) pinMode(m.btn[b], INPUT_PULLUP);
      hapticsBegin();
      allHeld = 0;
    }
  } else allHeld = 0;

  // re-arm after a clean 30 ms release; fire the hold thump at 500 ms
  static uint32_t upSince[3] = {0, 0, 0};
  static bool holdFired[3] = {false, false, false};
  uint32_t now = millis();
  for (uint8_t b = 0; b < 3; b++) {
    if (!p[b]) {
      if (!upSince[b]) upSince[b] = now;
      if (!armed[b] && now - upSince[b] > 30) { armed[b] = true; pressed[b] = false; holdFired[b] = false; }
    } else {
      upSince[b] = 0;
      if (pressed[b] && !holdFired[b] && now - pressedAt[b] >= HOLD_MS) { holdFired[b] = true; hapticStart(HAPTIC_HOLD_US); }
    }
  }

  // redraw only when something on screen changes
  static uint8_t lastMask = 0xFF; static bool lastDot = false;
  uint8_t mask = p[0] | (p[1] << 1) | (p[2] << 2);
  bool dot = (millis() / 400) % 2;
  if (mask == lastMask && dot == lastDot) { delay(2); return; }
  lastMask = mask; lastDot = dot;

  char l1[22], l2[22], l3[22];
  snprintf(l1, sizeof l1, "DECKY POCKET  test");
  snprintf(l2, sizeof l2, " %s    %s    %s", p[0] ? "[<]" : " < ", p[1] ? "[o]" : " o ", p[2] ? "[>]" : " > ");
  snprintf(l3, sizeof l3, " %-3s    %-3s    %-3s", pinName(m.btn[0]), pinName(m.btn[1]), pinName(m.btn[2]));
  oled.clearDisplay();
  oled.setCursor(0, 0);  oled.print(l1);
  oled.setCursor(0, 12); oled.print(l2);
  oled.setCursor(0, 24); oled.print(l3);
  // animated dot proves the loop is alive
  oled.fillRect(124, 0, 4, 4, dot ? SSD1306_WHITE : SSD1306_BLACK);
  oled.display();
}
