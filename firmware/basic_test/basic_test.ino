/*
  Decky basic test: screen + 3 buttons + motor. USB power only.
  Board: NodeMCU 1.0 (ESP-12E)   Serial Monitor: 115200
  Libraries: Adafruit SSD1306, Adafruit GFX

  Screen   SCL D1, SDA D2, VCC 3V, GND G
  Buttons  left D7, middle D6, right D5, other leg to G
  Motor    IN D8, VCC 3V, GND G

  Left = short buzz, middle = long buzz, right = double buzz.
  Two buzzes every 2 seconds at start-up = the screen was not found.
*/
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

const uint8_t SDA_PIN = D2, SCL_PIN = D1, MOTOR = D8;
const uint8_t BTN[3] = {D7, D6, D5};
const char* NAME[3] = {"LEFT", "MIDDLE", "RIGHT"};

Adafruit_SSD1306 oled(128, 32, &Wire, -1);

// Buzz patterns in ms: on, off, on. Zero means skip.
const uint16_t PATTERN[3][3] = {{60, 0, 0}, {400, 0, 0}, {80, 120, 80}};

bool wasDown[3];
uint32_t changedAt[3];
uint16_t presses[3];
int last = -1;

void buzz(const uint16_t* p) {
  digitalWrite(MOTOR, HIGH); delay(p[0]); digitalWrite(MOTOR, LOW);
  if (p[2]) {
    delay(p[1]);
    digitalWrite(MOTOR, HIGH); delay(p[2]); digitalWrite(MOTOR, LOW);
  }
}

uint8_t findScreen() {
  for (uint8_t address : {0x3C, 0x3D}) {
    Wire.beginTransmission(address);
    if (Wire.endTransmission() == 0) return address;
  }
  return 0;
}

void draw() {
  oled.clearDisplay();
  oled.setTextSize(1);
  oled.setCursor(0, 0);
  oled.print("DECKY TEST");
  oled.setTextSize(2);
  oled.setCursor(0, 11);
  oled.print(last < 0 ? "Press one" : NAME[last]);
  oled.setTextSize(1);
  oled.setCursor(92, 0);
  if (last >= 0) oled.printf("x%u", presses[last]);
  for (uint8_t i = 0; i < 3; i++) {          // one bar per button, filled while held
    if (wasDown[i]) oled.fillRect(i * 44, 28, 40, 4, SSD1306_WHITE);
    else            oled.drawRect(i * 44, 28, 40, 4, SSD1306_WHITE);
  }
  oled.display();
}

void setup() {
  pinMode(MOTOR, OUTPUT);
  digitalWrite(MOTOR, LOW);
  for (uint8_t pin : BTN) pinMode(pin, INPUT_PULLUP);
  Serial.begin(115200);
  Serial.println("\nDecky basic test");

  Wire.begin(SDA_PIN, SCL_PIN);
  uint8_t address;
  while (!(address = findScreen())) {
    Serial.println("Screen not found. Check VCC, GND, SCL (D1) and SDA (D2).");
    buzz(PATTERN[2]);
    delay(2000);
  }
  oled.begin(SSD1306_SWITCHCAPVCC, address);
  oled.setTextColor(SSD1306_WHITE);
  Serial.printf("Screen found at 0x%02X\n", address);
  draw();
  buzz(PATTERN[0]);
}

void loop() {
  for (uint8_t i = 0; i < 3; i++) {
    bool down = digitalRead(BTN[i]) == LOW;
    if (down == wasDown[i] || millis() - changedAt[i] < 30) continue;
    wasDown[i] = down;
    changedAt[i] = millis();
    if (down) {
      last = i;
      presses[i]++;
      Serial.printf("%s pressed (%u)\n", NAME[i], presses[i]);
    }
    draw();
    if (down) buzz(PATTERN[i]);
  }
  delay(2);
}
