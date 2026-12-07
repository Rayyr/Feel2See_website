// =====================================
// FEEL2SEE PIN ART - IMAGE TO RELIEF (21 x 21) - ONLY CHANNELS 13 AND 12 (PCA1)
// Servos 3-4 (channels 13, 12) push together, hold, return at each row
// All other servos do not move
// 2 x TB6600 (common cathode) + 2 x PCA9685 + continuous servos
//
// The heightmap is NOT compiled in anymore. It arrives at runtime, so a
// new picture needs no new upload:
//   - from the ESP32 WiFi bridge on Serial1 (pins 18 TX1 / 19 RX1), or
//   - from agent.py on a laptop over USB (Serial), for testing.
// Both ports use the same protocol; every reply goes out on both.
//
// Protocol (115200 baud, one line per message):
//   ESP32 / agent -> Arduino:
//     PING
//     MAP 21 21 <882 hex chars> <checksum 4 hex>   (row 0 first, 21 values per row)
//     START
//     STOP
//   Arduino -> ESP32 / agent:
//     READY <checksum of loaded map | NONE>
//     MAPOK <checksum>   /  MAPERR <reason>
//     STARTED / ROW <k> 21 / DONE / STOPPED / BUSY / NOMAP
//
// The START button (pin 8 to GND) also draws the last loaded map.
// =====================================

#include <Wire.h>
#include <Adafruit_PWMServoDriver.h>

// Function declarations (lets the sketch compile in any order)
void printHex4(uint16_t v);
void printReady();
void drawImage();
void goHome();
void rowAction(int imgRow);
bool groupHasWork(int g);
void runTimed(int pulse, unsigned long times[], int first, int last);
void stopAllServos();
void setDirection(bool down);
bool moveSteps(long steps);
void waitMs(unsigned long ms);
void requestStart();
void requestStop();
void pollInputs();

// =====================================
// OUTPUT: every message goes to USB (Serial Monitor) and to the ESP32
// =====================================
class BothPorts : public Print {
public:
  size_t write(uint8_t c) override {
    Serial.write(c);
    Serial1.write(c);
    return 1;
  }
  size_t write(const uint8_t *buf, size_t n) override {
    Serial.write(buf, n);
    Serial1.write(buf, n);
    return n;
  }
};
BothPorts Out;

// =====================================
// HEIGHTMAP (filled at runtime by the ESP32 or agent)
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
#define STEP_PIN_1 3 //pul+
#define DIR_PIN_1  2 //dir+
#define STEP_PIN_2 6
#define DIR_PIN_2  7

//from stepper driver
const long  STEPS_PER_REV = 3200;

//properties of tool
const int   PULLEY_TEETH  = 20;
const float BELT_PITCH_MM = 2.0;

//how many pulses the stepper needs to move the board 1 mm.
const float STEPS_PER_MM  = STEPS_PER_REV / (PULLEY_TEETH * BELT_PITCH_MM);

const float FIRST_RISE_MM   = 15.0;   // from structure to get matched with row 1
const float ROW_DISTANCE_MM = 28.0;   // between rows (approx. between rods' centers)
const int   STEP_DELAY      = 1000;   //زمن الهاي او زمن اللو من ال pulse , so full pulse time=2000 micro sec
const bool  DOWN_LEVEL      = HIGH;   // HIGH = board goes down , LOW:board goes up ==== depends on motor coil wiring

//convert distances in mm into numbers of pulses for the stepper.
const long FIRST_STEPS = (long)(FIRST_RISE_MM   * STEPS_PER_MM + 0.5);//for the first rise from the structure to row 1.
const long ROW_STEPS   = (long)(ROW_DISTANCE_MM * STEPS_PER_MM + 0.5);//for each move from one row to the next.

// =====================================
// SERVOS (PCA9685, continuous rotation)
// =====================================
Adafruit_PWMServoDriver pca1 = Adafruit_PWMServoDriver(0x41);//left
Adafruit_PWMServoDriver pca2 = Adafruit_PWMServoDriver(0x40);//right

//pca deals with ticks not millisecs

const int SERVO_CENTER_PULSE = 307;// 307 ticks = 1.5 ms = stop point
const int SERVO_SPEED        = 60;//60 ticks
const int PUSH_PULSE   = SERVO_CENTER_PULSE - SERVO_SPEED;   // ticks unit,clockwise = push
const int RETURN_PULSE = SERVO_CENTER_PULSE + SERVO_SPEED;   // ticks unit,counterclockwise = return
const int OFF_PULSE    = 4096;                               // ticks unit,signal off = stop

// ---------- Groups ----------
// Each group = servos from index FIRST up to (not including) LAST in rods[]
const int NUM_GROUPS = 1;
const int GROUP_FIRST[NUM_GROUPS] = { 2 };   // servo 3 (channel 13)
const int GROUP_LAST [NUM_GROUPS] = { 4 };   // up to servo 4 (channel 12)

const unsigned long GROUP_DELAY_MS = 6000;   // pause between two groups (not used with 1 group)

// ---------- Rod geometry ----------
const float MAX_PUSH_MM = 60.0;   // pin push for level 255 (6 cm)
const float OFFSET_MM   = 37.0;   // rack travel before it touches its pin
const float MIN_PUSH_MM = 2.0;    // smaller pushes are skipped (not reliable)

const unsigned long HOLD_MS   = 3000; // racks stay out before returning
const unsigned long SETTLE_MS = 500;  // pause after return, before the board moves

// ---------- One entry per servo ----------
struct RodServo {
  Adafruit_PWMServoDriver* pca;
  uint8_t channel;
  uint8_t column;       // column it pushes: 1 ... 21
  float   pushSpeed;    // mm/s while pushing    (CALIBRATE)
  float   returnSpeed;  // mm/s while returning  (CALIBRATE)
};

RodServo rods[] = {
  // pca    ch  col  push  return
  //left pca
  { &pca1, 15,  1, 65.0, 65.0 },   // servo 1
  { &pca1, 14,  2, 65.0, 65.0 },   // servo 2
  { &pca1, 13,  3, 65.0, 65.0 },   // servo 3   <- moves
  { &pca1, 12,  4, 65.0, 65.0 },   // servo 4   <- moves
  { &pca1, 11,  5, 65.0, 65.0 },   // servo 5
  { &pca1, 10,  6, 65.0, 65.0 },   // servo 6
  { &pca1,  9,  7, 65.0, 65.0 },   // servo 7
  { &pca1,  8,  8, 65.0, 65.0 },   // servo 8
  { &pca1,  7,  9, 65.0, 65.0 },   // servo 9
  { &pca1,  6, 10, 65.0, 65.0 },   // servo 10
  { &pca1,  5, 11, 65.0, 65.0 },   // servo 11  (not working - check)

  //right pca
  { &pca2,  9, 12, 65.0, 65.0 },   // servo 12
  { &pca2,  8, 13, 65.0, 65.0 },   // servo 13
  { &pca2,  7, 14, 65.0, 65.0 },   // servo 14
  { &pca2,  6, 15, 65.0, 65.0 },   // servo 15
  { &pca2,  5, 16, 65.0, 65.0 },   // servo 16
  { &pca2,  4, 17, 65.0, 65.0 },   // servo 17
  { &pca2,  3, 18, 65.0, 65.0 },   // servo 18
  { &pca2,  2, 19, 65.0, 65.0 },   // servo 19
  { &pca2,  1, 20, 65.0, 65.0 },   // servo 20
  { &pca2,  0, 21, 65.0, 65.0 },   // servo 21
};

const int NUM_RODS = sizeof(rods) / sizeof(rods[0]);

unsigned long pushTime[NUM_RODS];     // ms each servo turns while pushing
unsigned long returnTime[NUM_RODS];   // ms each servo turns while returning

// =====================================
// START / STOP CONTROL
// =====================================
// Button between this pin and GND. -1 = no button.
// (Pins 2, 3, 6, 7 are used by the steppers, A4/A5 by I2C.)
const int START_BUTTON = 8;

bool drawing          = false;  // true while an image is being drawn
bool startRequested   = false;
bool stopRequested    = false;
bool homing           = false;  // going back to the start (can't be stopped)
bool movingDown       = false;
long boardPosSteps    = 0;      // how far the board is above its start position


// =====================================
// SETUP - prepares the machine, then waits for START
// =====================================
void setup() {
  Serial.begin(115200);    // USB: Serial Monitor / agent.py
  Serial1.begin(115200);   // ESP32 WiFi bridge (TX1 = 18, RX1 = 19)

  pinMode(STEP_PIN_1, OUTPUT);  pinMode(DIR_PIN_1, OUTPUT);
  pinMode(STEP_PIN_2, OUTPUT);  pinMode(DIR_PIN_2, OUTPUT);
  digitalWrite(STEP_PIN_1, LOW);
  digitalWrite(STEP_PIN_2, LOW);

  if (START_BUTTON >= 0) pinMode(START_BUTTON, INPUT_PULLUP);

  pca1.begin(); pca1.setOscillatorFrequency(27000000); pca1.setPWMFreq(50);
  pca2.begin(); pca2.setOscillatorFrequency(27000000); pca2.setPWMFreq(50);
  delay(10);
  stopAllServos();

  Out.print("Grid: ");
  Out.print(HM_ROWS); Out.print(" rows x ");
  Out.print(HM_COLS); Out.println(" columns");

  printReady();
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

void loop() {
  pollInputs();

  if (startRequested) {
    startRequested = false;
    drawImage();
  }
}

// =====================================
// DRAW THE IMAGE (same order as before)
// =====================================
void drawImage() {
  drawing = true;
  stopRequested = false;
  Out.println(F("STARTED"));

  // ---------- GO UP ROW BY ROW ----------
  // Board starts at the bottom, so it draws the image from its LAST row upward
  for (int k = 0; k < HM_ROWS; k++) {
    setDirection(false);
    bool moved = moveSteps(k == 0 ? FIRST_STEPS : ROW_STEPS);  // 1st special row
    if (!moved) break;                                           // STOP while moving

    rowAction(HM_ROWS - 1 - k);

    Out.print(F("ROW "));
    Out.print(k + 1);
    Out.print(' ');
    Out.println(HM_ROWS);

    if (stopRequested) break;
  }

  // ---------- GO BACK DOWN TO THE START ----------
  bool stopped = stopRequested;
  Out.println(stopped ? F("Stopped - going back down to the start")
                         : F("Image finished - going back down to the start"));
  goHome();

  drawing = false;
  stopRequested = false;
  Out.println(stopped ? F("STOPPED") : F("DONE"));
}

// Back to where the board was before START, so the next START lines up again
void goHome() {
  homing = true;
  setDirection(true);
  moveSteps(boardPosSteps);
  homing = false;
}

// =====================================
// ONE ROW: group by group -> push, hold, return, wait
// =====================================
void rowAction(int imgRow) {
  Out.print("Image row ");
  Out.println(imgRow);

  // ---------- Calculate each servo's push and return time ----------
  for (int i = 0; i < NUM_RODS; i++) {
    pushTime[i] = 0;
    returnTime[i] = 0;

    int col = rods[i].column - 1;                   // column 1 -> index 0
    if (col < 0 || col >= HM_COLS) continue;

    //This line reads one pin's push level from the height map
    uint8_t level = heightmap[imgRow][col];
    float depth = level / 255.0 * MAX_PUSH_MM;      // mm the pin must move

    if (depth < MIN_PUSH_MM) continue;              // near 0: no push

    float travel = depth + OFFSET_MM;               // mm the rack must move

    pushTime[i]   = (unsigned long)(travel / rods[i].pushSpeed   * 1000.0);//from speed=distance/time
    returnTime[i] = (unsigned long)(travel / rods[i].returnSpeed * 1000.0);
  }

  // ---------- Groups one after another ----------
  for (int g = 0; g < NUM_GROUPS; g++) {
    if (!groupHasWork(g)) continue;                 // nothing to push in this group: skip

    Out.print("  group "); Out.print(g + 1); Out.println(": push");
    runTimed(PUSH_PULSE, pushTime, GROUP_FIRST[g], GROUP_LAST[g]);
    waitMs(HOLD_MS);                                // STOP ends the hold early

    // Racks always return, even after STOP
    Out.print("  group "); Out.print(g + 1); Out.println(": return");
    runTimed(RETURN_PULSE, returnTime, GROUP_FIRST[g], GROUP_LAST[g]);

    if (stopRequested) break;                       // skip the remaining groups
    if (g < NUM_GROUPS - 1) waitMs(GROUP_DELAY_MS); // pause before the next group
  }

  delay(SETTLE_MS);
}

// True if at least one servo in group g has something to push
bool groupHasWork(int g) {
  for (int i = GROUP_FIRST[g]; i < GROUP_LAST[g]; i++) {
    if (pushTime[i] > 0) return true;
  }
  return false;
}

// =====================================
// Run servos 'first' .. 'last - 1' together, each stops after its own time
// =====================================
void runTimed(int pulse, unsigned long times[], int first, int last) {
  bool running[NUM_RODS];
  bool anyRunning = false;

  for (int i = first; i < last; i++) {
    running[i] = (times[i] > 0);
    if (running[i]) {
      rods[i].pca->setPWM(rods[i].channel, 0, pulse);        // start turning
      anyRunning = true;
    }
  }

  unsigned long t0 = millis();
  while (anyRunning) {
    unsigned long elapsed = millis() - t0;
    anyRunning = false;
    for (int i = first; i < last; i++) {
      if (!running[i]) continue;
      if (elapsed >= times[i]) {
        rods[i].pca->setPWM(rods[i].channel, 0, OFF_PULSE);
        running[i] = false;
      } else {
        anyRunning = true;
      }
    }
  }
}

void stopAllServos() {
  for (int i = 0; i < NUM_RODS; i++) {
    rods[i].pca->setPWM(rods[i].channel, 0, OFF_PULSE);
  }
}

// =====================================
// STEPPER HELPERS
// =====================================
void setDirection(bool down) {
  movingDown = down;
  bool level = down ? DOWN_LEVEL : !DOWN_LEVEL;
  digitalWrite(DIR_PIN_1, level);
  digitalWrite(DIR_PIN_2, level);
  delayMicroseconds(50);
}

//each step is a pulse
// Returns false if STOP was pressed during the move (not while going home)
bool moveSteps(long steps) {
  for (long i = 0; i < steps; i++) {
    digitalWrite(STEP_PIN_1, HIGH);//first half of pulse
    digitalWrite(STEP_PIN_2, HIGH);
    delayMicroseconds(STEP_DELAY);
    digitalWrite(STEP_PIN_1, LOW);//2nd half of pulse
    digitalWrite(STEP_PIN_2, LOW);
    delayMicroseconds(STEP_DELAY);

    boardPosSteps += movingDown ? -1 : 1;           // remember where the board is

    if ((i & 63) == 0) {                            // check for STOP every 64 steps
      pollInputs();
      if (stopRequested && !homing) return false;
    }
  }
  return true;
}

// =====================================
// INPUTS: USB commands and the START button
// =====================================
void waitMs(unsigned long ms) {
  unsigned long t0 = millis();
  while (millis() - t0 < ms) {
    pollInputs();
    if (stopRequested) return;
  }
}

void requestStart() {
  if (drawing) Out.println(F("BUSY"));
  else if (!mapLoaded) Out.println(F("NOMAP"));
  else startRequested = true;
}

void requestStop() {
  if (drawing && !homing) stopRequested = true;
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
