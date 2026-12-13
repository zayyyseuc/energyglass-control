// Energyglass — BLE servo controller
// Board : Seeed Studio XIAO MG24 (Silicon Labs Arduino core)
// Servo : MG90S, signal on D1, power from VBUS (USB 5V) + GND, 470–1000uF cap across VBUS/GND
//
// Arduino IDE settings:
//   Tools > Board            : Seeed Studio XIAO MG24 (Sense)
//   Tools > Protocol stack   : BLE (Arduino)      <-- required for ArduinoBLE
//
// Commands (BLE write to CMD characteristic, or type into Serial Monitor @115200, newline-terminated):
//   A<deg>        go to angle smoothly            e.g. A45
//   P0..P3        preset Full 0 / High 35 / Low 75 / Boundary 130
//   D<deg>        slow "drain" to angle            e.g. D130
//   OPEN          opening: MAX (130) -> 0 -> 75
//   RELAX         75 -> 0
//   RECHARGE      ease back to 0 over ~4 s
//   NUDGE         go to boundary, then 2x small bounce (120<->130)
//   BREATHE       +-35 deg oscillation around current angle until next command
//   HOME          smooth return to 0
//   SWEEP         HOME, pause, 0 -> 130, pause, 130 -> 0
//   STOP          freeze at current angle
// State (READ / NOTIFY on STATE characteristic): "angle,target,moving,action"

#include <ArduinoBLE.h>
#include <EEPROM.h>
#include "ServoPwm.h"

// ---------- tuning ----------
const int   SERVO_PIN       = D1;
const float MIN_ANGLE       = 0;     // soft limits; use 2 / 128 if the mechanism stalls at the ends
const float MAX_ANGLE       = 130;
const float PRESETS[4]      = {0, 35, 75, 130};
const float MOVE_SPEED      = 40;    // deg/s for A / P / HOME
const float DRAIN_SPEED     = 4;     // deg/s for D (slow energy drain)
const uint32_t RECHARGE_MS  = 4000;
const float OPEN_END       = 75;    // OPEN: MAX_ANGLE -> 0 -> OPEN_END
const float RELAX_FROM     = 75;    // RELAX: RELAX_FROM -> 0
const float BOOT_ANGLE     = 130;   // on power-up, move smoothly here so the piece starts closed
const uint32_t STEP_PAUSE_MS = 400; // pause between the steps of OPEN / RELAX
const float BREATHE_AMP    = 35;    // deg, +-amplitude of BREATHE
const uint32_t BREATHE_PERIOD_MS = 6000;
const uint32_t DETACH_AFTER = 800;   // ms idle before PWM is cut (stops buzzing)
// If the twisted rods spring back when the servo goes limp, set this to false:
// the servo then keeps holding its angle (slight hum, but position stays true).
const bool  DETACH_WHEN_IDLE = true;
const uint32_t TICK_MS      = 10;
const uint32_t NOTIFY_MS    = 100;
// MG90S pulse range. Calibrate if 0/130 deg do not match the mechanism.
const int PULSE_MIN_US = 500;   // 0 deg
const int PULSE_MAX_US = 2500;  // 180 deg

// ---------- BLE ----------
BLEService        glassService("a3c10001-6d7e-4f2b-9b1a-2e5f0c8e4b10");
BLEStringCharacteristic cmdChar  ("a3c10002-6d7e-4f2b-9b1a-2e5f0c8e4b10", BLEWrite | BLEWriteWithoutResponse, 32);
BLEStringCharacteristic stateChar("a3c10003-6d7e-4f2b-9b1a-2e5f0c8e4b10", BLERead | BLENotify, 40);

// ---------- motion engine ----------
// A motion is a small queue of segments. Every segment starts from wherever the
// servo currently is, so interrupting / chaining never causes a jump.
enum Ease : uint8_t { LINEAR, IN_OUT, OUT };
struct Segment { float target; float speed; uint32_t durMs; Ease ease; uint32_t holdMs; };

const int MAX_SEG = 12;
Segment queue[MAX_SEG];
int qLen = 0, qIdx = 0;

float    current     = 0;      // last angle written to the servo
float    segStart    = 0;
uint32_t segStartMs  = 0;
uint32_t segDurMs    = 0;
bool     segHolding  = false;
uint32_t holdStartMs = 0;
bool     moving      = false;
bool     breathing   = false;
float    breatheCenter = 0;
uint32_t breatheStartMs = 0;
uint32_t idleSinceMs = 0;
String   action      = "idle";

ServoPwm servo;

// ---------- persistence: remember last angle across power cycles ----------
const int EE_MAGIC_ADDR = 0, EE_ANGLE_ADDR = 1;
const uint8_t EE_MAGIC = 0xE6;

float loadAngle() {
  if (EEPROM.read(EE_MAGIC_ADDR) != EE_MAGIC) return MIN_ANGLE;
  int a = EEPROM.read(EE_ANGLE_ADDR);
  return constrain((float)a, MIN_ANGLE, MAX_ANGLE);
}

void saveAngle(float a) {
  uint8_t v = (uint8_t)lroundf(a);
  if (EEPROM.read(EE_ANGLE_ADDR) != v) EEPROM.write(EE_ANGLE_ADDR, v);
  if (EEPROM.read(EE_MAGIC_ADDR) != EE_MAGIC) EEPROM.write(EE_MAGIC_ADDR, EE_MAGIC);
}

// ---------- helpers ----------
float clampAngle(float a) { return constrain(a, MIN_ANGLE, MAX_ANGLE); }

int angleToUs(float a) {
  return PULSE_MIN_US + (int)lroundf(a * (PULSE_MAX_US - PULSE_MIN_US) / 180.0f);
}

void writeServo(float a) {
  current = clampAngle(a);
  if (!servo.attached()) servo.attach(SERVO_PIN, angleToUs(current));
  servo.writeMicroseconds(angleToUs(current));
}

float applyEase(float t, Ease e) {
  switch (e) {
    case IN_OUT: return t < 0.5f ? 2 * t * t : 1 - powf(-2 * t + 2, 2) / 2;
    case OUT:    return 1 - (1 - t) * (1 - t) * (1 - t);
    default:     return t;
  }
}

void clearQueue() { qLen = 0; qIdx = 0; moving = false; breathing = false; segHolding = false; }

// speed > 0 : duration derived from distance; otherwise use durMs
void push(float target, float speed, uint32_t durMs, Ease ease, uint32_t holdMs = 0) {
  if (qLen >= MAX_SEG) return;
  queue[qLen++] = { clampAngle(target), speed, durMs, ease, holdMs };
}

void beginSegment() {
  Segment &s = queue[qIdx];
  segStart   = current;
  segStartMs = millis();
  float dist = fabsf(s.target - segStart);
  segDurMs   = s.speed > 0 ? (uint32_t)(dist / s.speed * 1000.0f) : s.durMs;
  if (dist < 0.5f) segDurMs = 0;
  if (segDurMs > 0 && segDurMs < 150) segDurMs = 150;
  segHolding = false;
}

void start(const String &name) {
  action = name;
  if (qLen == 0) { moving = false; return; }
  qIdx = 0;
  moving = true;
  beginSegment();
}

// ---------- commands ----------
void handleCommand(String cmd) {
  cmd.trim();
  cmd.toUpperCase();
  if (cmd.length() == 0) return;
  Serial.print("cmd: "); Serial.println(cmd);

  clearQueue();   // every new command replaces the running one, starting from the current angle

  if (cmd == "STOP") {
    action = "idle";
    saveAngle(current);
    idleSinceMs = millis();
  } else if (cmd == "HOME") {
    push(MIN_ANGLE, MOVE_SPEED, 0, IN_OUT);
    start(cmd);
  } else if (cmd == "OPEN") {
    push(MAX_ANGLE, MOVE_SPEED, 0, IN_OUT, STEP_PAUSE_MS);
    push(MIN_ANGLE, MOVE_SPEED, 0, IN_OUT, STEP_PAUSE_MS);
    push(OPEN_END,  MOVE_SPEED, 0, IN_OUT);
    start(cmd);
  } else if (cmd == "RELAX") {
    push(RELAX_FROM, MOVE_SPEED, 0, IN_OUT, STEP_PAUSE_MS);
    push(MIN_ANGLE,  MOVE_SPEED, 0, IN_OUT);
    start(cmd);
  } else if (cmd == "RECHARGE") {
    push(MIN_ANGLE, 0, RECHARGE_MS, OUT);
    start(cmd);
  } else if (cmd == "SWEEP") {
    push(MIN_ANGLE, MOVE_SPEED, 0, IN_OUT, 500);   // protective homing first
    push(MAX_ANGLE, 0, 3000, IN_OUT, 500);
    push(MIN_ANGLE, 0, 3000, IN_OUT);
    start(cmd);
  } else if (cmd == "NUDGE") {
    push(MAX_ANGLE, MOVE_SPEED, 0, IN_OUT, 150);
    for (int i = 0; i < 2; i++) {
      push(MAX_ANGLE - 10, 0, 180, IN_OUT);
      push(MAX_ANGLE, 0, 180, IN_OUT, 120);
    }
    start(cmd);
  } else if (cmd == "BREATHE") {
    breatheCenter = constrain(current, MIN_ANGLE + BREATHE_AMP, MAX_ANGLE - BREATHE_AMP);
    push(breatheCenter, MOVE_SPEED, 0, IN_OUT);   // move into a range where +-BREATHE_AMP fits
    start(cmd);
    breathing = true;                              // oscillation starts after the queue ends
  } else if (cmd[0] == 'P' && cmd.length() == 2 && cmd[1] >= '0' && cmd[1] <= '3') {
    push(PRESETS[cmd[1] - '0'], MOVE_SPEED, 0, IN_OUT);
    start(cmd);
  } else if (cmd[0] == 'A' && cmd.length() > 1) {
    push(cmd.substring(1).toFloat(), MOVE_SPEED, 0, IN_OUT);
    start(cmd);
  } else if (cmd[0] == 'D' && cmd.length() > 1) {
    push(cmd.substring(1).toFloat(), DRAIN_SPEED, 0, LINEAR);
    start(cmd);
  } else {
    Serial.println("unknown command");
    action = "idle";
  }
}

// ---------- state ----------
String stateString() {
  float target = moving ? queue[qIdx].target : current;
  bool active = moving || breathing;
  return String(current, 1) + "," + String(target, 0) + "," + (active ? "1" : "0") + "," + action;
}

uint32_t lastNotify = 0;
String lastState;

void publishState(bool force) {
  if (!force && millis() - lastNotify < NOTIFY_MS) return;
  String s = stateString();
  if (s == lastState && !force) return;
  lastNotify = millis();
  lastState = s;
  stateChar.writeValue(s);
}

// ---------- motion tick ----------
void tick() {
  uint32_t now = millis();

  if (moving) {
    Segment &s = queue[qIdx];
    if (!segHolding) {
      float t = segDurMs == 0 ? 1.0f : (float)(now - segStartMs) / segDurMs;
      if (t >= 1.0f) {
        writeServo(s.target);
        segHolding = true;
        holdStartMs = now;
      } else {
        writeServo(segStart + (s.target - segStart) * applyEase(t, s.ease));
      }
    }
    if (segHolding && now - holdStartMs >= s.holdMs) {
      if (++qIdx < qLen) {
        beginSegment();
      } else {
        moving = false;
        qLen = 0;
        if (breathing) breatheStartMs = now;
        else { action = "idle"; saveAngle(current); idleSinceMs = now; }
        publishState(true);
      }
    }
    return;
  }

  if (breathing) {
    float phase = (float)(now - breatheStartMs) / BREATHE_PERIOD_MS * 2 * PI;
    writeServo(breatheCenter + BREATHE_AMP * sinf(phase));
    return;
  }

  if (DETACH_WHEN_IDLE && servo.attached() && now - idleSinceMs > DETACH_AFTER) {
    servo.detach();
  }
}

// ---------- setup / loop ----------
void setup() {
  Serial.begin(115200);
  uint32_t t0 = millis();
  while (!Serial && millis() - t0 < 1500) {}

  // Boot: assume the servo is still where we last left it, and hold that angle
  // first, so power-up never snaps the mechanism. Commands then move smoothly.
  current = loadAngle();
  writeServo(current);
  idleSinceMs = millis();
  Serial.print("boot angle: "); Serial.println(current);

  if (!BLE.begin()) {
    Serial.println("BLE init failed");
    while (true) delay(1000);
  }
  BLE.setLocalName("Energyglass");
  BLE.setDeviceName("Energyglass");
  BLE.setAdvertisedService(glassService);
  glassService.addCharacteristic(cmdChar);
  glassService.addCharacteristic(stateChar);
  BLE.addService(glassService);
  stateChar.writeValue(stateString());
  BLE.advertise();
  Serial.println("advertising as Energyglass");

  // Then ease to the starting pose for the show (started after BLE init so the
  // time spent there does not count as motion progress).
  push(BOOT_ANGLE, MOVE_SPEED, 0, IN_OUT);
  start("BOOT");
}

uint32_t lastTick = 0;
String serialBuf;

void loop() {
  BLE.poll();

  if (cmdChar.written()) handleCommand(cmdChar.value());

  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n' || c == '\r') { handleCommand(serialBuf); serialBuf = ""; }
    else if (serialBuf.length() < 32) serialBuf += c;
  }

  if (millis() - lastTick >= TICK_MS) {
    lastTick = millis();
    tick();
    publishState(false);
  }
}
