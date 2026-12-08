// =====================================
// PIN ART - 6 GROUPS, SWAPPED ON THE WAY DOWN, MOTION BY TEETH
// (1) = PCA 0x41 (LEFT)    (2) = PCA 0x40 (RIGHT, sensors not connected yet)
// Going UP:   odd rows -> groups 1,2,3   even rows -> groups 4,5,6
// Going DOWN: odd rows -> groups 4,5,6   even rows -> groups 1,2,3
// One group at a time, 1 s between groups
// Each servo stops when Mega A says its sensor counted the teeth
// Each servo has its own speed in ticks (smaller = slower), so fast servos
// can be slowed down and the sensors can see every tooth
// After each move, the counted teeth of every servo are printed
//
// ---------- FEEL2SEE WEBSITE LINK (ESP32) ----------
// heightmap.h is NOT needed anymore. The picture arrives at runtime:
//   website -> server -> ESP32 (WiFi) -> this Mega on Serial1
// So a new picture needs no new upload.
//
// Wiring to the ESP32:
//   Mega pin 19 (RX1) <- ESP32 GPIO17 (TX2)
//   Mega pin 18 (TX1) -> ESP32 GPIO16 (RX2) through a divider (1k / 2k)
//   GND <-> GND
// Mega A stays on Serial2 (pins 16/17) exactly as before.
//
// Protocol on Serial1 (and USB, for testing), 115200 baud, one line each:
//   ESP32 -> Mega B:  PING
//                     MAP 21 21 <882 hex chars> <checksum 4 hex>
//                     START
//                     STOP
//   Mega B -> ESP32:  READY <checksum of loaded map | NONE>
//                     MAPOK <checksum> / MAPERR <reason>
//                     STARTED / ROW <done> <total> / DONE / STOPPED
//                     BUSY / NOMAP / WORKING (keep-alive during long moves)
//
// The START button (pin 8 to GND) also draws the last picture received.
// =====================================

#include <Wire.h>
#include <Adafruit_PWMServoDriver.h>

// =====================================
// HEIGHTMAP (filled at runtime by the ESP32)
// =====================================
#define HM_ROWS 21
#define HM_COLS 21
const int HM_SIZE = HM_ROWS * HM_COLS;

uint8_t  heightmap[HM_ROWS][HM_COLS];   // 0 = no push ... 255 = full push
bool     mapLoaded   = false;
uint16_t mapChecksum = 0;

// =====================================
// STEPPERS (TB6600, common cathode, EN disconnected)
// =====================================
#define STEP_PIN_1 3   // PUL+ driver 1
#define DIR_PIN_1  2   // DIR+ driver 1
#define STEP_PIN_2 6   // PUL+ driver 2
#define DIR_PIN_2  7   // DIR+ driver 2

const float STEPS_PER_MM  = 3200.0 / (20 * 2.0);   // 80 steps per mm
const float FIRST_RISE_MM = 15.0;                  // start -> row 1
const float ROW_PITCH_MM  = 28.0;                  // between two rows
const int   STEP_DELAY    = 1000;                  // µs HIGH + µs LOW per step
const bool  DOWN_LEVEL    = HIGH;                  // HIGH = board goes down

const unsigned long FIRST_STOP_MS = 2000;          // stop 2 s after the first 1.5 cm

long currentSteps = 0;                             // board position (0 = start)

// =====================================
// SERVOS (PCA9685, continuous rotation)
// =====================================
Adafruit_PWMServoDriver pcaLeft  = Adafruit_PWMServoDriver(0x41);   // (1)
Adafruit_PWMServoDriver pcaRight = Adafruit_PWMServoDriver(0x40);   // (2)
Adafruit_PWMServoDriver* PCA[2] = { &pcaLeft, &pcaRight };

const int8_t P1   = 0;      // (1) = 0x41
const int8_t P2   = 1;      // (2) = 0x40
const int8_t NONE = -1;     // empty slot

const int OFF_PULSE = 4096;                  // signal off = stop

const unsigned long MOVE_TIMEOUT_MS = 6000;  // safety only: stop if no DONE
const unsigned long REPORT_WAIT_MS  = 100;   // wait for Mega A's COUNT reply

// ---------- Timing ----------
const unsigned long HOLD_MS      = 500;    // racks stay out before returning
const unsigned long GROUP_GAP_MS = 1000;   // 1 s between groups
const unsigned long ROW_MIN_MS   = 7000;   // each row stop takes at least 7 s

// ---------- One servo ----------
struct Slot {
  int8_t  pca;          // P1 (0x41), P2 (0x40), or NONE
  int8_t  ch;           // channel on that PCA
  uint8_t col;          // image column it pushes (1 ... 21)
  int     center;       // stop point in ticks
  uint8_t sensor;       // sensor id on Mega A (0x41: = channel, 0x40: 16 + channel)
  int     speedTicks;   // ticks away from center: smaller = slower (TUNE)
};

// ---------- Groups ----------
// Columns: (1) 0x41 -> column = 16 - ch    (2) 0x40 -> column = 21 - ch
// PCA 0x40 servos are commented out until their sensors are connected
const int NUM_GROUPS = 6;
const int SLOTS      = 4;

Slot GROUPS[NUM_GROUPS][SLOTS] = {
  // ===== SET A: groups 1,2,3 =====
  // group 1
  { { P2, 0,  21, 299,  16,  35 },   // { P2,  0, 21, 307, 16, 45 },  0x40 - not connected yet
    { P2, 6,  15, 299,  22,  30 },   // { P2,  6, 15, 299, 22, 35 },  0x40 - not connected yet
    { P1,   5, 11, 302,  5, 25 },
    { P1,  11,  5, 303, 11, 33 } },

  // group 2
  { { P2, 2,  19, 299,  18,  55 },   // { P2,  2, 19, 299, 18, 55 },  0x40 - not connected yet
    { P2, 8,  13, 299,  24,  33 },   // { P2,  8, 13, 299, 24, 50 },  0x40 - not connected yet
    { P1,   7,  9, 302,  7, 35 },
    { P1,  13,  3, 303, 13, 35 } },

  // group 3
  { { P2, 4,  17, 299,  20,  47 },   // { P2,  4, 17, 299, 20, 45 },  0x40 - not connected yet
    { P1,   9,  7, 303,  9, 42 },
    { P1,  15,  1, 303, 15, 48 },
    { NONE, 0,  0, 307,  0,  0 } },

  // ===== SET B: groups 4,5,6 =====
  // group 4
  { { P2, 1,  20, 299,  17,  35 },   // { P2,  1, 20, 299, 17, 45 },  0x40 - not connected yet
    { P2, 5,  16, 299,  21,  31 },   // { P2,  5, 16, 299, 21, 45 },  0x40 - not connected yet
    { P1,   6, 10, 303,  6, 37 },
    { P1,  10,  6, 302, 10, 37 } },

  // group 5
  { { P2, 3,  18, 299,  19,  45 },   // { P2,  3, 18, 299, 19, 45 },  0x40 - not connected yet
    { P2, 7,  14, 299,  23,  35 },   // { P2,  7, 14, 299, 23, 45 },  0x40 - not connected yet
    { P1,   8,  8, 302,  8, 45 },
    { P1,  12,  4, 303, 12, 45 } },

  // group 6
  { { P2, 9,  12, 299,  25,  35 },   // { P2,  9, 12, 299, 25, 45 },  0x40 - not connected yet
    { P1,  14,  2, 307, 14, 45 },
    { NONE, 0,  0, 307,  0,  0 },
    { NONE, 0,  0, 307,  0,  0 } },
};

// =====================================
// START / STOP CONTROL
// =====================================
const int START_BUTTON = 8;      // button to GND; -1 = no button

bool drawing        = false;     // true while a picture is being drawn
bool startRequested = false;
bool stopRequested  = false;
int  progressDone   = 0;         // rows drawn so far (both passes)
int  progressTotal  = 0;         // rows to draw (both passes)
unsigned long lastOutMs = 0;     // last line sent to the ESP32

// Function declarations (lets the sketch compile in any order)
void printHex4(uint16_t v);
void printReady();
void drawImage();
bool moveToSteps(long target, bool allowStop);
void waitMs(unsigned long ms);
void requestStart();
void requestStop();
void pollInputs();
void stopAllServos();
void setDirection(bool down);
long rowSteps(int row);
void drawRow(int machineRow, bool goingUp);
void visitRow(int r, bool goingUp);
bool rowHasWork(int machineRow, bool goingUp);
void runGroup(int g, int teeth[], bool push);
long askCount(uint8_t sensor);

// =====================================
// OUTPUT TO THE ESP32: status lines go to USB and to the ESP32 (Serial1).
// The normal log messages (Serial.print) stay on USB only.
// =====================================
class BothPorts : public Print {
public:
  size_t write(uint8_t c) override {
    Serial.write(c);
    Serial1.write(c);
    lastOutMs = millis();
    return 1;
  }
  size_t write(const uint8_t *buf, size_t n) override {
    Serial.write(buf, n);
    Serial1.write(buf, n);
    lastOutMs = millis();
    return n;
  }
};
BothPorts Out;

// Which groups work at a row:
//   Going UP:   odd -> groups 1,2,3 (index 0-2)   even -> groups 4,5,6 (index 3-5)
//   Going DOWN: odd -> groups 4,5,6               even -> groups 1,2,3
bool groupForRow(int g, int machineRow, bool goingUp) {
  bool oddRow = (machineRow % 2 == 1);
  bool setA   = (g < 3);                 // groups 1,2,3
  bool setAworks = (oddRow == goingUp);  // up+odd or down+even -> set A
  return setA ? setAworks : !setAworks;
}

// =====================================
// SETUP - prepares the machine, then waits for a picture and START
// =====================================
void setup() {
  Serial.begin(115200);                  // USB: log messages
  Serial1.begin(115200);                 // ESP32 (TX1 = 18, RX1 = 19)
  Serial2.begin(115200);                 // to Mega A (TX2 = 16, RX2 = 17)
  Serial2.setTimeout(20);

  pinMode(STEP_PIN_1, OUTPUT);  pinMode(DIR_PIN_1, OUTPUT);
  pinMode(STEP_PIN_2, OUTPUT);  pinMode(DIR_PIN_2, OUTPUT);
  digitalWrite(STEP_PIN_1, LOW);
  digitalWrite(STEP_PIN_2, LOW);
  if (START_BUTTON >= 0) pinMode(START_BUTTON, INPUT_PULLUP);

  pcaLeft.begin();  pcaLeft.setOscillatorFrequency(27000000);  pcaLeft.setPWMFreq(50);
  pcaRight.begin(); pcaRight.setOscillatorFrequency(27000000); pcaRight.setPWMFreq(50);
  delay(10);
  stopAllServos();

  Serial.println("Waiting for a picture from the website (ESP32)");
  printReady();
}

void loop() {
  pollInputs();

  if (startRequested) {
    startRequested = false;
    drawImage();
  }
}

// =====================================
// DRAW THE PICTURE (what setup() used to do)
// =====================================
void drawImage() {
  drawing = true;
  stopRequested = false;
  Out.println(F("STARTED"));

  delay(1000);                           // same 1 s pause as before the first rise

  // ---------- 1) Rise 1.5 cm and stop 2 s ----------
  Serial.println("Stepper: rise 1.5 cm");
  if (moveToSteps(rowSteps(1), true)) waitMs(FIRST_STOP_MS);

  // ---------- 2) Find the last row that has values (in either pass) ----------
  int lastRow = 0;
  progressTotal = 0;
  progressDone = 0;
  for (int r = 1; r <= HM_ROWS; r++) {
    if (rowHasWork(r, true) || rowHasWork(r, false)) lastRow = r;
    if (rowHasWork(r, true))  progressTotal++;
    if (rowHasWork(r, false)) progressTotal++;
  }
  Serial.print("Last row with values: ");
  Serial.println(lastRow);
  Out.print(F("ROW 0 "));
  Out.println(progressTotal);

  // ---------- 3) Going UP: rows 1, 2, 3 ... lastRow ----------
  Serial.println("=== Going UP ===");
  for (int r = 1; r <= lastRow && !stopRequested; r++) visitRow(r, true);

  // ---------- 4) Going DOWN: rows lastRow ... 1 ----------
  Serial.println("=== Going DOWN ===");
  for (int r = lastRow; r >= 1 && !stopRequested; r--) visitRow(r, false);

  // ---------- 5) Back down to the start (also after STOP) ----------
  bool stopped = stopRequested;
  Serial.println(stopped ? "Stopped - back down to start" : "Stepper: back down to start");
  moveToSteps(0, false);

  drawing = false;
  stopRequested = false;
  Serial.println("Done");
  Out.println(stopped ? F("STOPPED") : F("DONE"));
}

// =====================================
// ROW HELPERS
// =====================================

// Machine row 1 = bottom row of the image (last row of the heightmap)
int imgRowOf(int machineRow) {
  return HM_ROWS - machineRow;
}

// Number of teeth to push for a heightmap value
int teethForLevel(uint8_t level) {
  if      (level >= 171) return 29;   // 171-255 -> 6 cm
  else if (level >= 86) return 23;   // 86-170 -> 4 cm
  else if (level >= 1)  return 16;   // 1-85    -> 2 cm
  else                   return 0;    // 0       -> no push
}

// Teeth for a servo slot in an image row
int teethOf(const Slot& s, int imgRow) {
  int c = s.col - 1;
  if (c < 0 || c >= HM_COLS) return 0;
  uint8_t level = heightmap[imgRow][c];
  return teethForLevel(level);
}

// True if a group has something to push in this image row
bool groupHasWork(int g, int imgRow) {
  for (int k = 0; k < SLOTS; k++) {
    const Slot& s = GROUPS[g][k];
    if (s.pca != NONE && teethOf(s, imgRow) > 0) return true;
  }
  return false;
}

// True if the groups of this row (for this direction) have something to push
bool rowHasWork(int machineRow, bool goingUp) {
  int img = imgRowOf(machineRow);
  if (img < 0 || img >= HM_ROWS) return false;
  for (int g = 0; g < NUM_GROUPS; g++) {
    if (groupForRow(g, machineRow, goingUp) && groupHasWork(g, img)) return true;
  }
  return false;
}

// Go to a row and draw it, only if this pass has something to push there
void visitRow(int r, bool goingUp) {
  if (!rowHasWork(r, goingUp)) return;

  Serial.print("Stepper: go to row ");
  Serial.print(r);
  Serial.println(goingUp ? " (up)" : " (down)");
  if (!moveToSteps(rowSteps(r), true)) return;   // STOP while moving
  drawRow(r, goingUp);

  progressDone++;
  Out.print(F("ROW "));
  Out.print(progressDone);
  Out.print(' ');
  Out.println(progressTotal);
}

// =====================================
// DRAW ONE ROW: the 3 groups of this row/direction one after another,
//               1 s between groups, row takes at least 7 s
// =====================================
void drawRow(int machineRow, bool goingUp) {
  unsigned long rowStart = millis();
  int img = imgRowOf(machineRow);

  Serial.print("Row "); Serial.print(machineRow);
  Serial.print(" (image row "); Serial.print(img); Serial.println(")");

  bool first = true;
  for (int g = 0; g < NUM_GROUPS; g++) {
    if (stopRequested) break;                             // STOP: no new group
    if (!groupForRow(g, machineRow, goingUp)) continue;   // not this row's groups
    if (!groupHasWork(g, img)) continue;                  // nothing to push

    if (!first) waitMs(GROUP_GAP_MS);                     // 1 s between groups
    first = false;
    if (stopRequested) break;

    int teeth[SLOTS];
    for (int k = 0; k < SLOTS; k++) {
      const Slot& s = GROUPS[g][k];
      teeth[k] = (s.pca == NONE) ? 0 : teethOf(s, img);
    }

    Serial.print("  group "); Serial.print(g + 1); Serial.println(": push");
    runGroup(g, teeth, true);                             // clockwise
    waitMs(HOLD_MS);                                      // STOP ends the hold early
    Serial.print("  group "); Serial.print(g + 1); Serial.println(": return");
    runGroup(g, teeth, false);                            // racks ALWAYS go back
  }

  // Make the row stop last at least 7 s
  while (millis() - rowStart < ROW_MIN_MS && !stopRequested) {
    pollInputs();
  }
}

// =====================================
// Ask Mega A how many teeth a sensor counted since its last GO
// Returns -1 if no reply
// =====================================
long askCount(uint8_t sensor) {
  while (Serial2.available()) Serial2.read();     // clear old messages
  Serial2.print("REPORT "); Serial2.println(sensor);

  unsigned long t0 = millis();
  while (millis() - t0 < REPORT_WAIT_MS) {
    if (!Serial2.available()) continue;
    String msg = Serial2.readStringUntil('\n');
    msg.trim();
    if (!msg.startsWith("COUNT")) continue;

    int sp1 = msg.indexOf(' ');
    int sp2 = msg.indexOf(' ', sp1 + 1);
    if (sp1 < 0 || sp2 < 0) continue;
    int id = msg.substring(sp1 + 1, sp2).toInt();
    if (id == sensor) return msg.substring(sp2 + 1).toInt();
  }
  return -1;
}

// =====================================
// Run the servos of one group together, each at its own speed.
// Each servo stops when Mega A says its sensor counted the teeth.
// Then the counted teeth of each servo are printed.
// =====================================
void runGroup(int g, int teeth[], bool push) {
  while (Serial2.available()) Serial2.read();     // clear old messages

  bool running[SLOTS];
  bool moved[SLOTS];
  bool timedOut[SLOTS];
  int  left = 0;

  // Ask Mega A to count for every servo that moves
  for (int k = 0; k < SLOTS; k++) {
    const Slot& s = GROUPS[g][k];
    running[k]  = (s.pca != NONE) && (teeth[k] > 0);
    moved[k]    = running[k];
    timedOut[k] = false;
    if (!running[k]) continue;

    Serial2.print("GO ");
    Serial2.print(s.sensor);
    Serial2.print(" ");
    Serial2.println(teeth[k]);
    left++;
  }
  if (left == 0) return;
  delay(10);

  // Start them together, each with its own speed
  for (int k = 0; k < SLOTS; k++) {
    if (!running[k]) continue;
    const Slot& s = GROUPS[g][k];
    int pulse = push ? s.center - s.speedTicks : s.center + s.speedTicks;
    PCA[s.pca]->setPWM(s.ch, 0, pulse);
  }

  unsigned long t0 = millis();
  while (left > 0) {
    pollInputs();                                   // hear STOP from the website

    // ---- Sensor says done ----
    while (Serial2.available()) {
      String msg = Serial2.readStringUntil('\n');
      msg.trim();
      if (!msg.startsWith("DONE")) continue;
      int id = msg.substring(5).toInt();

      for (int k = 0; k < SLOTS; k++) {
        const Slot& s = GROUPS[g][k];
        if (running[k] && s.sensor == id) {
          PCA[s.pca]->setPWM(s.ch, 0, s.center);   // stop (brake)
          running[k] = false;
          left--;
        }
      }
    }

    // ---- Safety: no DONE for too long ----
    if (millis() - t0 > MOVE_TIMEOUT_MS) {
      for (int k = 0; k < SLOTS; k++) {
        if (!running[k]) continue;
        const Slot& s = GROUPS[g][k];
        PCA[s.pca]->setPWM(s.ch, 0, s.center);
        running[k]  = false;
        timedOut[k] = true;
      }
      left = 0;
    }
  }

  delay(200);                                       // let them brake
  for (int k = 0; k < SLOTS; k++) {
    const Slot& s = GROUPS[g][k];
    if (s.pca != NONE) PCA[s.pca]->setPWM(s.ch, 0, OFF_PULSE);
  }

  // ---- Print the teeth each servo really counted ----
  for (int k = 0; k < SLOTS; k++) {
    if (!moved[k]) continue;
    const Slot& s = GROUPS[g][k];
    long counted = askCount(s.sensor);

    Serial.print("    ch "); Serial.print(s.ch);
    Serial.print("  target "); Serial.print(teeth[k]);
    Serial.print("  counted ");
    if (counted >= 0) Serial.print(counted); else Serial.print("?");
    Serial.println(timedOut[k] ? "  (TIMEOUT - check sensor)" : "");
  }
}

void stopAllServos() {
  for (int ch = 0; ch < 16; ch++) {
    pcaLeft.setPWM(ch, 0, OFF_PULSE);
    pcaRight.setPWM(ch, 0, OFF_PULSE);
  }
}

// =====================================
// STEPPER HELPERS
// =====================================

// Absolute position (steps from the start) of machine row 1 ... 21
long rowSteps(int row) {
  float mm = FIRST_RISE_MM + (row - 1) * ROW_PITCH_MM;
  return (long)(mm * STEPS_PER_MM + 0.5);
}

// Move to an absolute position, up or down, in one continuous move.
// currentSteps is updated every step, so it stays right even after STOP.
// Returns false if STOP stopped the move (only when allowStop is true).
bool moveToSteps(long target, bool allowStop) {
  if (target == currentSteps) return true;
  bool down = target < currentSteps;
  setDirection(down);                        // down if target is lower

  long n = 0;
  while (currentSteps != target) {
    digitalWrite(STEP_PIN_1, HIGH);
    digitalWrite(STEP_PIN_2, HIGH);
    delayMicroseconds(STEP_DELAY);
    digitalWrite(STEP_PIN_1, LOW);
    digitalWrite(STEP_PIN_2, LOW);
    delayMicroseconds(STEP_DELAY);
    currentSteps += down ? -1 : 1;

    if ((++n & 63) == 0) {                   // every 64 steps (~0.13 s)
      pollInputs();
      if (allowStop && stopRequested) return false;
    }
  }
  return true;
}

void setDirection(bool down) {
  bool level = down ? DOWN_LEVEL : !DOWN_LEVEL;
  digitalWrite(DIR_PIN_1, level);
  digitalWrite(DIR_PIN_2, level);
  delayMicroseconds(50);
}

// =====================================
// WEBSITE / ESP32 COMMANDS
// =====================================

// Wait, but keep listening; STOP ends the wait early
void waitMs(unsigned long ms) {
  unsigned long t0 = millis();
  while (millis() - t0 < ms) {
    pollInputs();
    if (stopRequested) return;
  }
}

void printHex4(uint16_t v) {
  const char *hex = "0123456789ABCDEF";
  for (int shift = 12; shift >= 0; shift -= 4) Out.print(hex[(v >> shift) & 0xF]);
}

void printReady() {
  Out.print(F("READY "));
  if (mapLoaded) printHex4(mapChecksum);
  else Out.print(F("NONE"));
  Out.println();
}

void requestStart() {
  if (drawing) Out.println(F("BUSY"));
  else if (!mapLoaded) Out.println(F("NOMAP"));
  else startRequested = true;
}

void requestStop() {
  if (drawing) stopRequested = true;
}

// ---------- Line parser (one per port, so USB and ESP32 never mix) ----------
// Reads the long MAP line character by character, so no big line buffer.
int hexVal(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  return -1;
}

struct LineParser {
  char     cmdBuf[8];
  byte     cmdLen;
  byte     tokenIdx;     // 0 = command, 1.. = arguments
  bool     tokenOpen;
  uint8_t  mapBuf[HM_SIZE];   // incoming map, copied only if it is valid
  int      nibbles;
  int      mapRows, mapCols;
  uint16_t sumRx;
  bool     mapBad;

  LineParser() { reset(); }

  void reset() {
    cmdLen = 0; cmdBuf[0] = '\0'; tokenIdx = 0; tokenOpen = false;
    nibbles = 0; mapRows = 0; mapCols = 0; sumRx = 0; mapBad = false;
  }

  bool isMap() { return strcmp(cmdBuf, "MAP") == 0; }

  void addChar(char c) {
    tokenOpen = true;
    if (tokenIdx == 0) {
      if (cmdLen < sizeof(cmdBuf) - 1) { cmdBuf[cmdLen++] = c; cmdBuf[cmdLen] = '\0'; }
      return;
    }
    if (!isMap()) return;                       // other commands have no arguments
    if (tokenIdx == 1 || tokenIdx == 2) {       // rows, cols
      if (c < '0' || c > '9') { mapBad = true; return; }
      int &v = (tokenIdx == 1) ? mapRows : mapCols;
      if (v < 1000) v = v * 10 + (c - '0');
    } else if (tokenIdx == 3) {                 // map data in hex
      int h = hexVal(c);
      if (h < 0 || nibbles >= HM_SIZE * 2) { mapBad = true; return; }
      if (nibbles % 2 == 0) mapBuf[nibbles / 2] = h << 4;
      else mapBuf[nibbles / 2] |= h;
      nibbles++;
    } else if (tokenIdx == 4) {                 // checksum in hex
      int h = hexVal(c);
      if (h < 0) { mapBad = true; return; }
      sumRx = (sumRx << 4) | h;
    }
  }

  void endToken() {
    if (tokenOpen) { tokenIdx++; tokenOpen = false; }
  }

  void finishMap() {
    if (drawing)                                   { Out.println(F("BUSY")); return; }
    if (mapRows != HM_ROWS || mapCols != HM_COLS)  { Out.println(F("MAPERR size")); return; }
    if (mapBad || nibbles != HM_SIZE * 2)          { Out.println(F("MAPERR data")); return; }
    uint16_t sum = 0;
    for (int i = 0; i < HM_SIZE; i++) sum += mapBuf[i];
    if (sum != sumRx)                              { Out.println(F("MAPERR checksum")); return; }
    memcpy(heightmap, mapBuf, HM_SIZE);
    mapLoaded = true;
    mapChecksum = sum;
    Serial.println("New picture received from the website");
    Out.print(F("MAPOK "));
    printHex4(sum);
    Out.println();
  }

  void finishLine() {
    endToken();
    if (strcmp(cmdBuf, "START") == 0)      requestStart();
    else if (strcmp(cmdBuf, "STOP") == 0)  requestStop();
    else if (strcmp(cmdBuf, "PING") == 0)  printReady();
    else if (isMap())                      finishMap();
    reset();
  }

  void feed(char c) {
    if (c == '\r') return;
    if (c == '\n') finishLine();
    else if (c == ' ') endToken();
    else addChar(c);
  }
};

LineParser usbParser;    // Serial  (USB)
LineParser espParser;    // Serial1 (ESP32)

void pollInputs() {
  // Commands from USB and from the ESP32, each with its own parser
  while (Serial.available())  usbParser.feed(Serial.read());
  while (Serial1.available()) espParser.feed(Serial1.read());

  // Long moves: tell the ESP32 we are still alive (ESP32 only, keeps the USB log clean)
  if (drawing && millis() - lastOutMs > 3000) {
    Serial1.println(F("WORKING"));
    lastOutMs = millis();
  }

  // Button: press = start, press while drawing = stop
  if (START_BUTTON < 0) return;
  static bool lastPressed = false;
  static unsigned long lastChange = 0;
  bool pressed = digitalRead(START_BUTTON) == LOW;
  if (pressed != lastPressed && millis() - lastChange > 50) {
    lastChange = millis();
    lastPressed = pressed;
    if (pressed) {
      if (drawing) requestStop();
      else requestStart();
    }
  }
}
