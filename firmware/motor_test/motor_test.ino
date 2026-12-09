// Decky Pocket - motor test on D8 only: cycles through buzz patterns, name on screen.
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
Adafruit_SSD1306 oled(128, 32, &Wire, -1);
const uint8_t M = 15;   // D8
void label(const char* t) {
  oled.clearDisplay(); oled.setTextSize(1); oled.setCursor(0, 0); oled.print("MOTOR TEST  D8");
  oled.setTextSize(2); oled.setCursor(0, 14); oled.print(t); oled.display();
  Serial.println(t);
}
void on(uint16_t ms) { digitalWrite(M, HIGH); delay(ms); digitalWrite(M, LOW); }
void setup() {
  pinMode(M, OUTPUT); digitalWrite(M, LOW);
  Serial.begin(115200);
  Wire.begin(4, 5); oled.begin(SSD1306_SWITCHCAPVCC, 0x3C); oled.setTextColor(SSD1306_WHITE);
}
void loop() {
  label("TAP");    on(80);  delay(1500);
  label("BUZZ");   on(300); delay(1500);
  label("DOUBLE"); on(100); delay(120); on(100); delay(1500);
  label("LONG");   on(1500); delay(1500);
  label("PULSE");  for (int i = 0; i < 5; i++) { on(60); delay(140); } delay(1500);
  label("SOFT");   // PWM half power
  analogWriteRange(255); analogWrite(M, 140); delay(1500); analogWrite(M, 0); digitalWrite(M, LOW);
  delay(1500);
}
