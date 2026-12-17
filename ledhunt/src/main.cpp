// Find which GPIO, if any, drives the onboard LED.
//
// Drives one pin at a time, HIGH for 4 s then LOW for 1 s, announcing each on
// serial. Watch the board and note the number on screen when it lights up.
//
// Deliberately avoids pins that would break the chip or the link:
//   0,1,3     strapping / USB serial
//   6-11      SPI flash — touching these bricks the boot
//   12        flash voltage strapping
//   34-39     input only, cannot drive anything
//
// Run `pio device monitor` in another terminal to see the pin numbers.

#include <Arduino.h>

namespace {

// Candidate LED pins on ESP32 dev boards, most likely first.
constexpr uint8_t kPins[] = {2, 5, 4, 13, 14, 15, 16, 17, 18, 19, 21, 22, 23, 25, 26, 27, 32, 33};
constexpr size_t kPinCount = sizeof(kPins) / sizeof(kPins[0]);

constexpr unsigned long kOnMs = 4000;
constexpr unsigned long kOffMs = 1000;

}  // namespace

void setup() {
  Serial.begin(115200);
  delay(300);

  Serial.println();
  Serial.println("=== LED hunt ===");
  Serial.printf("%u candidate pins, %lums on / %lums off, repeating\n", (unsigned)kPinCount,
                (unsigned long)kOnMs, (unsigned long)kOffMs);
  Serial.println("Watch the board; note the GPIO number shown while it is lit.");
  Serial.println("=================");
}

void loop() {
  for (size_t i = 0; i < kPinCount; ++i) {
    const uint8_t pin = kPins[i];

    pinMode(pin, OUTPUT);
    digitalWrite(pin, HIGH);

    Serial.printf("\n>>> GPIO %u  is now HIGH (%lu ms) <<<\n", pin, (unsigned long)kOnMs);
    // Repeat so the number is still on screen if you look up late.
    for (unsigned long elapsed = 0; elapsed < kOnMs; elapsed += 500) {
      Serial.printf("    GPIO %u >>> ON\n", pin);
      delay(500);
    }

    digitalWrite(pin, LOW);
    pinMode(pin, INPUT);  // release the pin so nothing is left driven
    Serial.printf("    GPIO %u off\n", pin);
    delay(kOffMs);
  }

  Serial.println("\n=== full sweep done, repeating ===\n");
  delay(2000);
}
