// MicroRETCON radio bring-up probe — LilyGo T3-S3 (16 MB unit, MAC 10:51:DB).
// Empirical radio discovery, no protocol assumptions about which pin does
// what beyond the LilyGO-documented RST=8 + SPI 5/3/6/7 + CS=7:
//   Phase 1: BUSY discovery — a live SX1262 pulses BUSY high ~1-5 ms after
//            a reset pulse (calibrate). Sweep every GPIO (input, pulldown)
//            watching for that pulse. GPIOs are INPUTS only; nothing driven
//            except the documented reset pin.
//   Phase 2: with the top candidate(s) as BUSY, run raw SPI GetStatus
//            (0xC0) + OCP readback (0x1D 0x08E7 + NOP + data) and report.
// Phase 3: RadioLib begin() retry for comparison.
#include <Arduino.h>
#include <SPI.h>
#include <RadioLib.h>

#define RADIO_SCLK_PIN 5
#define RADIO_MISO_PIN 3
#define RADIO_MOSI_PIN 6
#define RADIO_CS_PIN   7
#define RADIO_RST_PIN  8
#define BOARD_LED      37

static SX1262 radio = new Module(RADIO_CS_PIN, 33, RADIO_RST_PIN, 34);

static uint8_t raw_status(uint8_t miso, uint8_t busy_pin);
static uint8_t raw_ocp(uint8_t miso);

static void reset_pulse() {
  digitalWrite(RADIO_RST_PIN, LOW); delayMicroseconds(200);
  digitalWrite(RADIO_RST_PIN, HIGH);
}

void setup() {
  Serial.begin(115200);
  rgbLedWrite(BOARD_LED, 0, 0, 40);
  delay(300);

  Serial.println("\n=== microRETCON radio-discovery probe ===");
  Serial.printf("chip=%s flash=%u MB build=%s %s\n", ESP.getChipModel(),
                ESP.getFlashChipSize() / 1024 / 1024, __DATE__, __TIME__);

  SPI.begin(RADIO_SCLK_PIN, RADIO_MISO_PIN, RADIO_MOSI_PIN);
  pinMode(RADIO_CS_PIN, OUTPUT); digitalWrite(RADIO_CS_PIN, HIGH);
  pinMode(RADIO_RST_PIN, OUTPUT); digitalWrite(RADIO_RST_PIN, HIGH);
  delay(50);

  // ---- Phase 1: busy-pulse sweep ------------------------------------------
  Serial.println("[p1] reset pulses; watching every GPIO for a BUSY pulse...");
  int pulse_pins[48];
  for (int i = 0; i < 48; i++) pulse_pins[i] = 0;
  for (int round = 0; round < 3; round++) {
    reset_pulse();
    uint32_t t0 = micros();
    for (int pin = 0; pin < 48; pin++) {
      if (pin == RADIO_RST_PIN || pin == RADIO_SCLK_PIN ||
          pin == RADIO_MISO_PIN || pin == RADIO_MOSI_PIN || pin == RADIO_CS_PIN) continue;
      pinMode(pin, INPUT_PULLDOWN);
    }
    // poll all pins for the next 10 ms, record highs
    while (micros() - t0 < 10000) {
      for (int pin = 0; pin < 48; pin++) {
        if (pin == RADIO_RST_PIN || pin == RADIO_SCLK_PIN ||
            pin == RADIO_MISO_PIN || pin == RADIO_MOSI_PIN || pin == RADIO_CS_PIN) continue;
        if (digitalRead(pin) == HIGH) pulse_pins[pin]++;
      }
    }
  }
  Serial.print("[p1] pins that saw HIGH during 3 post-reset windows:");
  for (int pin = 0; pin < 48; pin++) {
    if (pulse_pins[pin] > 0) Serial.printf(" %d(x%d)", pin, pulse_pins[pin]);
  }
  Serial.println();

  // ---- Phase 2: raw SPI GetStatus with each MISO candidate -----------------
  Serial.println("[p2] raw GetStatus per MISO candidate (SPI 5/? /6, CS 7, RST 8):");
  const uint8_t miso_cands[] = {3, 38, 36, 35, 21, 45, 15, 40, 41, 42, 4, 8};
  for (uint8_t miso : miso_cands) {
    if (miso == RADIO_MOSI_PIN) continue;
    uint8_t st = raw_status(miso, 34);
    Serial.printf("[p2] miso=%u status=0x%02X ocp=0x%02X\n", miso, st, raw_ocp(miso));
  }

  // ---- Phase 3: RadioLib on the documented map (again, fresh) --------------
  Serial.println("[p3] RadioLib begin() on 5/3/6/7 rst=8 busy=34 ...");
  for (int i = 0; i < 2; i++) {
    reset_pulse(); delay(20);
    int st = radio.begin(914.875f, 125.0f, 8, 5, 0x12, 14, 8, 1.8, false);
    Serial.printf("[p3] try %d code=%d\n", i, st);
    if (st == RADIOLIB_ERR_NONE) {
      Serial.println("[p3] SX1262 ALIVE");
      rgbLedWrite(BOARD_LED, 0, 40, 0);
      break;
    }
  }
  Serial.println("=== probe done ===");
}

static uint8_t raw_status(uint8_t miso, uint8_t busy_pin) {
  SPI.end();
  SPI.begin(RADIO_SCLK_PIN, miso, RADIO_MOSI_PIN);
  pinMode(busy_pin, INPUT_PULLDOWN);
  reset_pulse();
  uint32_t t0 = millis();
  while (digitalRead(busy_pin) == HIGH && millis() - t0 < 10) {}
  SPI.beginTransaction(SPISettings(1000000, MSBFIRST, SPI_MODE0));
  digitalWrite(RADIO_CS_PIN, LOW);
  SPI.transfer(0xC0); SPI.transfer(0x00);
  uint8_t st = SPI.transfer(0x00);
  digitalWrite(RADIO_CS_PIN, HIGH);
  SPI.endTransaction();
  SPI.end();
  return st;
}

static uint8_t raw_ocp(uint8_t miso) {
  SPI.end();
  SPI.begin(RADIO_SCLK_PIN, miso, RADIO_MOSI_PIN);
  SPI.beginTransaction(SPISettings(1000000, MSBFIRST, SPI_MODE0));
  digitalWrite(RADIO_CS_PIN, LOW);
  SPI.transfer(0x1D); SPI.transfer(0x08); SPI.transfer(0xE7);
  SPI.transfer(0x00);  // NOP before data
  uint8_t ocp = SPI.transfer(0x00);
  digitalWrite(RADIO_CS_PIN, HIGH);
  SPI.endTransaction();
  SPI.end();
  return ocp;
}

void loop() {
  rgbLedWrite(BOARD_LED, 0, 20, 0);
  delay(300);
  rgbLedWrite(BOARD_LED, 0, 0, 0);
  delay(700);
}