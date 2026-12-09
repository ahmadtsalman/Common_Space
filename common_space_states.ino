// =====================================================================
//  Common Space status light - ESP32-C3 + 16 NeoPixels + Bluetooth LE
// =====================================================================
//  Wiring : NeoPixel 5V -> 5V, GND -> GND, DIN -> D0
//           Battery: LiPo on the BAT+ / BAT- pads (back of XIAO), and a
//           100k/100k divider from BAT+ to D1 to GND to read the level
//  Library: Adafruit NeoPixel (BLE library is built into the ESP32 core)
//  Board  : your exact C3 board (e.g. XIAO_ESP32C3) so "D0" is defined
//
//  POWER : send "off" or hold BOOT 1.5 s to sleep; press RESET to wake.
//
//  STATES (send the name OR the number):
//    0  available  - solid green
//    1  upcoming   - yellow slowly turning red over 2 min
//    2  booked     - red breathing (space in use)
//    3  signin     - purple spinner (booking / sign-in in progress)
//    4  ending     - booking running out: 3 soft dim white pulses, then a
//                    white glow glides along; each time it reaches the end one
//                    more red LED turns white until all are white
//                    (then switches to "ended" automatically)
//    5  ended      - soft white breathing (your booking has ended)
//
//  HOW TO SWITCH STATES
//    Bluetooth: connect to "CommonSpace-01" (e.g. nRF Connect app),
//               write text like "booked" or "2" to the State characteristic.
//    Serial   : open Serial Monitor (115200, Newline) and type the same.
// =====================================================================

#include <Adafruit_NeoPixel.h>
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>
#include "driver/gpio.h"
#include "esp_sleep.h"

// ---------------- Hardware ----------------
#define LED_PIN    D0
#define NUM_LEDS   16
const uint8_t BRIGHTNESS = 80;       // overall cap 0-255 (lower = longer battery life)

// ---------------- Bluetooth ----------------
#define DEVICE_NAME   "CommonSpace-01"
#define SERVICE_UUID  "6e7a1000-4b5c-4f3a-9c1e-0c5a1e5d0001"
#define STATE_UUID    "6e7a1001-4b5c-4f3a-9c1e-0c5a1e5d0001"
#define BATTERY_UUID  "6e7a1002-4b5c-4f3a-9c1e-0c5a1e5d0001"

// ---------------- Battery ----------------
//  Battery + -> 100k -> D1 -> 100k -> GND   (halves the voltage so the ADC can read it)
#define BATTERY_PIN   D1
const float BATTERY_DIVIDER   = 2.0;     // (R1 + R2) / R2
const unsigned long BATTERY_MS = 10000;  // how often to measure

// ---------------- Timings (ms) ----------------
const unsigned long UPCOMING_MS      = 2UL * 60 * 1000;  // yellow -> red over 2 min
const unsigned long BOOKED_BREATH_MS = 4000;             // one red breath
const unsigned long SIGNIN_STEP_MS   = 70;               // spinner speed
const unsigned long ENDING_PULSE_MS  = 700;              // one soft dim-white pulse (x3)
const float         SWEEP_WIDTH      = 1.6;              // glow width of the moving white light (LEDs)
const unsigned long ENDING_MS        = 1UL * 60 * 1000;  // sweep countdown length (1 min)
const unsigned long ENDED_BREATH_MS  = 5000;             // one white breath

// ---------------- Colors ----------------
const uint32_t GREEN_RGB[3]  = {0, 180, 0};
const uint8_t  DIM_WHITE     = 40;

// =====================================================================

Adafruit_NeoPixel pixels(NUM_LEDS, LED_PIN, NEO_GRB + NEO_KHZ800);

enum State { AVAILABLE, UPCOMING, BOOKED, SIGNIN, ENDING, ENDED, NUM_STATES };
const char* STATE_NAMES[NUM_STATES] = {
  "available", "upcoming", "booked", "signin", "ending", "ended"
};

State state = AVAILABLE;
unsigned long stateStart = 0;
volatile int pendingState = -1;          // set by Bluetooth, applied in loop()
volatile bool pendingOff = false;        // "off" received -> go to deep sleep

// ---------------- Power ----------------
//  OFF  : send "off" (web page / Serial) or HOLD the BOOT button for 1.5 s.
//         LEDs fade out, Bluetooth stops, the chip goes into deep sleep.
//  ON   : press the RESET button on the board (it restarts as "available").
#define BOOT_BUTTON   9                  // XIAO ESP32-C3 BOOT button (GPIO 9)
const unsigned long OFF_HOLD_MS = 1500;
unsigned long bootPressedAt = 0;
BLECharacteristic* stateChar = nullptr;
BLECharacteristic* battChar  = nullptr;
unsigned long lastBattery = 0;

// ---------------- Helpers ----------------

// Returns 0.0 -> 1.0 -> 0.0 smoothly over one period
float wave(unsigned long t, unsigned long period) {
  float x = (t % period) / (float)period;
  return (1.0 - cos(x * 2.0 * PI)) / 2.0;
}

// Breathing level 0-255 with a small floor so it never goes fully dark
uint8_t breathLevel(unsigned long t, unsigned long period, uint8_t maxLevel) {
  uint8_t lvl = 8 + (uint8_t)(wave(t, period) * (maxLevel - 8));
  return pixels.gamma8(lvl);
}

// Accepts "booked", "BOOKED", "2", " booked\n", etc. Returns -1 if unknown.
int parseState(String s) {
  s.trim();
  s.toLowerCase();
  if (s.length() == 0) return -1;
  if (s.length() == 1 && isDigit(s[0])) {
    int n = s[0] - '0';
    return (n < NUM_STATES) ? n : -1;
  }
  for (int i = 0; i < NUM_STATES; i++) {
    if (s == STATE_NAMES[i]) return i;
  }
  // a few friendly aliases
  if (s == "occupied" || s == "inuse") return BOOKED;
  if (s == "soon")                     return UPCOMING;
  if (s == "sign-in" || s == "booking")return SIGNIN;
  if (s == "runningout")               return ENDING;
  return -1;
}

void enterState(int s) {
  state = (State)s;
  stateStart = millis();
  Serial.print("State -> ");
  Serial.println(STATE_NAMES[s]);
  if (stateChar) {
    stateChar->setValue((uint8_t*)STATE_NAMES[s], strlen(STATE_NAMES[s]));
  }
}

// ---------------- State animations ----------------

void drawAvailable() {
  pixels.fill(pixels.Color(GREEN_RGB[0], GREEN_RGB[1], GREEN_RGB[2]));
}

void drawUpcoming(unsigned long t) {
  // Yellow (255,160,0) fades to red (255,0,0) over UPCOMING_MS, then stays red
  float p = min(1.0f, t / (float)UPCOMING_MS);
  uint8_t g = (uint8_t)(160 * (1.0 - p));
  pixels.fill(pixels.Color(255, g, 0));
}

void drawBooked(unsigned long t) {
  pixels.fill(pixels.Color(breathLevel(t, BOOKED_BREATH_MS, 255), 0, 0));
}

void drawSignin(unsigned long t) {
  // Purple comet spinning around the ring
  int head = (t / SIGNIN_STEP_MS) % NUM_LEDS;
  const uint8_t tail[] = {255, 110, 45, 15, 5};
  pixels.clear();
  for (int k = 0; k < 5; k++) {
    int i = (head - k + NUM_LEDS) % NUM_LEDS;
    pixels.setPixelColor(i, pixels.Color(tail[k] * 6 / 10, 0, tail[k]));  // purple = red + blue
  }
}

// Mix two colors: k = 0 -> a, k = 1 -> b
uint32_t mixColor(uint8_t r1, uint8_t g1, uint8_t b1, uint8_t r2, uint8_t g2, uint8_t b2, float k) {
  return pixels.Color(r1 + (r2 - r1) * k, g1 + (g2 - g1) * k, b1 + (b2 - b1) * k);
}

// Smooth 0..1 ease in/out
float smooth01(float x) {
  x = constrain(x, 0.0f, 1.0f);
  return x * x * (3.0f - 2.0f * x);
}

void drawEnding(unsigned long t) {
  const unsigned long introMs = 3 * ENDING_PULSE_MS;   // 3 soft pulses

  // 1) Three smooth dim-white pulses over red
  if (t < introMs) {
    float k = wave(t, ENDING_PULSE_MS);                 // 0 -> 1 -> 0
    pixels.fill(mixColor(255, 0, 0, DIM_WHITE, DIM_WHITE, DIM_WHITE, k));
    return;
  }

  // 2) Fluid sweep countdown.
  //    Sweep #1 crosses 16 LEDs, #2 crosses 15, ... #16 crosses 1 (136 "LED-lengths" total).
  //    Progress is a float, so the white glow glides between LEDs instead of jumping.
  const float total = NUM_LEDS * (NUM_LEDS + 1) / 2.0f;
  float progress = (t - introMs) / (float)ENDING_MS * total;

  if (progress >= total) {               // all white -> booking has ended
    pixels.fill(pixels.Color(255, 255, 255));
    enterState(ENDED);
    return;
  }

  int whiteCount = 0;
  float rem = progress;
  while (whiteCount < NUM_LEDS && rem >= (NUM_LEDS - whiteCount)) {
    rem -= (NUM_LEDS - whiteCount);
    whiteCount++;
  }
  int redCount = NUM_LEDS - whiteCount;

  // Sweeper glides (with ease in/out) from LED 0 to the last red LED,
  // where it "lands" and that LED stays white.
  float pos = smooth01(rem / redCount) * (redCount - 1);

  for (int i = 0; i < NUM_LEDS; i++) {
    if (i >= redCount) {                 // already counted down
      pixels.setPixelColor(i, pixels.Color(255, 255, 255));
      continue;
    }
    float d = fabs(i - pos);
    float k = smooth01(1.0f - d / SWEEP_WIDTH);         // soft glow, ~2 LEDs wide
    pixels.setPixelColor(i, mixColor(255, 0, 0, 255, 255, 255, k));
  }
}

void drawEnded(unsigned long t) {
  uint8_t w = breathLevel(t, ENDED_BREATH_MS, 160);
  pixels.fill(pixels.Color(w, w, w));
}

// ---------------- Battery ----------------

// Typical 1-cell LiPo resting voltage -> percent (approximate)
int batteryPercent(float v) {
  const float V[] = {3.30, 3.55, 3.65, 3.70, 3.75, 3.80, 3.85, 3.92, 4.00, 4.10, 4.20};
  const int   P[] = {   0,   10,   20,   30,   40,   50,   60,   70,   80,   90,  100};
  if (v <= V[0])  return 0;
  if (v >= V[10]) return 100;
  for (int i = 1; i < 11; i++) {
    if (v < V[i]) return P[i-1] + (v - V[i-1]) / (V[i] - V[i-1]) * (P[i] - P[i-1]);
  }
  return 100;
}

void updateBattery() {
  uint32_t mv = 0;
  for (int i = 0; i < 16; i++) mv += analogReadMilliVolts(BATTERY_PIN);   // average out noise
  float volts = (mv / 16) * BATTERY_DIVIDER / 1000.0;

  // Below 2.5 V means nothing is connected to the divider
  int pct = (volts < 2.5) ? -1 : batteryPercent(volts);

  char buf[16];
  snprintf(buf, sizeof(buf), "%d,%.2f", pct, volts);   // e.g. "87,4.03"
  if (battChar) battChar->setValue((uint8_t*)buf, strlen(buf));
  Serial.printf("Battery: %.2f V  (%d%%)\n", volts, pct);
}

// ---------------- Bluetooth callbacks ----------------

class StateCallbacks : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic* c) override {
    // .c_str() works whether getValue() returns String (core 3.x) or std::string (core 2.x)
    String v = String(c->getValue().c_str());
    v.trim(); v.toLowerCase();
    if (v == "off" || v == "sleep") { pendingOff = true; return; }
    int s = parseState(v);
    if (s >= 0) pendingState = s;
  }
};

class ServerCallbacks : public BLEServerCallbacks {
  void onConnect(BLEServer* s) override    { Serial.println("BLE client connected"); }
  void onDisconnect(BLEServer* s) override {
    Serial.println("BLE client disconnected - advertising again");
    BLEDevice::startAdvertising();
  }
};

void setupBluetooth() {
  BLEDevice::init(DEVICE_NAME);
  BLEServer* server = BLEDevice::createServer();
  server->setCallbacks(new ServerCallbacks());

  BLEService* service = server->createService(SERVICE_UUID);
  stateChar = service->createCharacteristic(
      STATE_UUID,
      BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_WRITE);
  stateChar->setCallbacks(new StateCallbacks());
  battChar = service->createCharacteristic(BATTERY_UUID, BLECharacteristic::PROPERTY_READ);
  service->start();

  BLEAdvertising* adv = BLEDevice::getAdvertising();
  adv->addServiceUUID(SERVICE_UUID);
  adv->setScanResponse(true);
  BLEDevice::startAdvertising();
}

// ---------------- Power off (deep sleep) ----------------

void powerOff() {
  Serial.println("Powering off - press RESET to turn back on");

  // Fade whatever is showing down to black so it's clear the light is turning off
  for (int b = BRIGHTNESS; b >= 0; b -= 4) {
    pixels.setBrightness(b);
    pixels.show();
    delay(12);
  }
  pixels.clear();
  pixels.show();

  // Hold the LED data line LOW so noise can't switch the LEDs on while asleep
  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, LOW);
  gpio_hold_en((gpio_num_t)LED_PIN);
  gpio_deep_sleep_hold_en();

  delay(100);
  esp_deep_sleep_start();               // radio + CPU off; only RESET wakes it
}

void checkBootButton() {
  if (digitalRead(BOOT_BUTTON) == LOW) {
    if (bootPressedAt == 0) bootPressedAt = millis();
    if (millis() - bootPressedAt >= OFF_HOLD_MS) powerOff();
  } else {
    bootPressedAt = 0;
  }
}

// ---------------- Main ----------------

void setup() {
  gpio_hold_dis((gpio_num_t)LED_PIN);    // release the LED pin after waking up
  gpio_deep_sleep_hold_dis();
  setCpuFrequencyMhz(80);                // lower clock = less current; 80 MHz is enough for BLE + LEDs
  pinMode(BOOT_BUTTON, INPUT_PULLUP);

  Serial.begin(115200);
  Serial.setTimeout(50);

  pixels.begin();
  pixels.setBrightness(BRIGHTNESS);
  pixels.clear();
  pixels.show();

  setupBluetooth();
  updateBattery();
  enterState(AVAILABLE);

  Serial.println("Common Space light ready.");
  Serial.println("Type a state: available(0) upcoming(1) booked(2) signin(3) ending(4) ended(5), or off");
}

void loop() {
  if (pendingOff) powerOff();
  checkBootButton();

  // Apply a state change that arrived over Bluetooth
  if (pendingState >= 0) {
    enterState(pendingState);
    pendingState = -1;
  }

  // Apply a state change typed in the Serial Monitor
  if (Serial.available()) {
    String line = Serial.readStringUntil('\n');
    String cmd = line; cmd.trim(); cmd.toLowerCase();
    if (cmd == "off" || cmd == "sleep") powerOff();
    int s = parseState(line);
    if (s >= 0) enterState(s);
    else        Serial.println("Unknown state: " + line);
  }

  unsigned long t = millis() - stateStart;
  switch (state) {
    case AVAILABLE: drawAvailable();  break;
    case UPCOMING:  drawUpcoming(t);  break;
    case BOOKED:    drawBooked(t);    break;
    case SIGNIN:    drawSignin(t);    break;
    case ENDING:    drawEnding(t);    break;
    case ENDED:     drawEnded(t);     break;
    default: break;
  }
  pixels.show();

  if (millis() - lastBattery >= BATTERY_MS) {
    lastBattery = millis();
    updateBattery();
  }
  delay(10);
}
