// Decky Pocket - motor finder: drives each spare pin HIGH for 1.5 s, one at a time.
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
Adafruit_SSD1306 oled(128, 32, &Wire, -1);
const uint8_t P[] = {15, 16, 0, 2};          // D8 D0 D3 D4
const char*   N[] = {"D8", "D0", "D3", "D4"};
void setup() {
  Serial.begin(115200);
  for (uint8_t i = 0; i < 4; i++) { pinMode(P[i], OUTPUT); digitalWrite(P[i], LOW); }
  Wire.begin(4, 5);                           // SDA D2, SCL D1
  oled.begin(SSD1306_SWITCHCAPVCC, 0x3C);
  oled.setTextColor(SSD1306_WHITE);
}
void loop() {
  for (uint8_t i = 0; i < 4; i++) {
    oled.clearDisplay(); oled.setTextSize(1); oled.setCursor(0, 0); oled.print("MOTOR FINDER");
    oled.setTextSize(2); oled.setCursor(0, 14); oled.print(N[i]); oled.print(" ON"); oled.display();
    Serial.printf("%s HIGH\n", N[i]);
    digitalWrite(P[i], HIGH); delay(1500); digitalWrite(P[i], LOW);
    oled.clearDisplay(); oled.setTextSize(1); oled.setCursor(0, 0); oled.print("MOTOR FINDER");
    oled.setCursor(0, 16); oled.print("all off"); oled.display();
    delay(700);
  }
}
