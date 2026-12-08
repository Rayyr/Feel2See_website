// =====================================
// MEGA A: SENSOR BOARD (counts teeth for every servo)
// Serial2 to Mega B: TX2 = 16, RX2 = 17, common GND
// Mega B -> A : "GO <id> <teeth>"   start counting sensor <id> from 0
//               "REPORT <id>"       ask how many teeth sensor <id> counted
// Mega A -> B : "DONE <id>"          sensor <id> reached its teeth
//               "COUNT <id> <n>"     teeth counted since the last GO
// Sensor id: PCA 0x41 -> id = channel (5 ... 15)
//            PCA 0x40 -> id = 16 + channel (16 ... 25)
// =====================================

struct Sensor {
  uint8_t id;     // sensor id (see above)
  uint8_t pin;    // Arduino pin of the sensor DO
};

Sensor SENSORS[] = {
  // ----- PCA 0x41 -----
  {  5, 53 },     // channel 5
  {  6, 52 },     // channel 6
  {  7, 50 },     // channel 7
  {  8, 51 },     // channel 8
  {  9, 48 },     // channel 9
  { 10, 49 },     // channel 10
  { 11, 46 },     // channel 11
  { 12, 44 },     // channel 12
  { 13, 42 },     // channel 13
  { 14, 22 },     // channel 14
  { 15, 24 },     // channel 15

  // ----- PCA 0x40 (id = 16 + channel) -----
  { 16 + 0, 23 },   // channel 0  (NOT pin 0 - move the wire to pin 23)
  { 16 + 1, 37 },   // channel 1
  { 16 + 2, 39 },   // channel 2
  { 16 + 3, 41 },   // channel 3
  { 16 + 4, 36 },   // channel 4
  { 16 + 5, 38 },   // channel 5
  { 16 + 6, 40 },   // channel 6
  { 16 + 7, 43 },   // channel 7
  { 16 + 8, 45 },   // channel 8
  { 16 + 9, 47 },   // channel 9
};

const int NUM_SENSORS = sizeof(SENSORS) / sizeof(SENSORS[0]);
const unsigned long MIN_GAP_MS = 3;     // ignore noise shorter than 3 ms
const bool DEBUG = false;               // true = print every tooth (slower)

long pulses[NUM_SENSORS];
long target[NUM_SENSORS];
bool active[NUM_SENSORS];
int  last[NUM_SENSORS];
unsigned long lastEdge[NUM_SENSORS];

int indexOfId(int id) {
  for (int i = 0; i < NUM_SENSORS; i++) if (SENSORS[i].id == id) return i;
  return -1;
}

void handleCommand(String cmd) {
  // ---- "GO <id> <teeth>" ----
  if (cmd.startsWith("GO")) {
    int sp1 = cmd.indexOf(' ');
    int sp2 = cmd.indexOf(' ', sp1 + 1);
    if (sp1 < 0 || sp2 < 0) return;

    int  id = cmd.substring(sp1 + 1, sp2).toInt();
    long t  = cmd.substring(sp2 + 1).toInt();
    int  i  = indexOfId(id);
    if (i < 0) {
      Serial.print("Unknown sensor id "); Serial.println(id);
      return;
    }

    target[i] = t;
    pulses[i] = 0;                      // count starts from 0
    last[i]   = digitalRead(SENSORS[i].pin);
    active[i] = true;
    Serial.print("GO sensor "); Serial.print(id);
    Serial.print(", target "); Serial.println(t);
  }

  // ---- "REPORT <id>" ----
  else if (cmd.startsWith("REPORT")) {
    int id = cmd.substring(7).toInt();
    int i  = indexOfId(id);
    if (i < 0) return;

    Serial2.print("COUNT "); Serial2.print(id);
    Serial2.print(" ");      Serial2.println(pulses[i]);
    Serial.print("sensor "); Serial.print(id);
    Serial.print(" counted "); Serial.print(pulses[i]); Serial.println(" teeth");
  }
}

void setup() {
  Serial.begin(115200);                 // Serial Monitor of Mega A
  Serial2.begin(115200);                // to Mega B
  Serial2.setTimeout(20);

  for (int i = 0; i < NUM_SENSORS; i++) {
    pinMode(SENSORS[i].pin, INPUT_PULLUP);
    last[i]     = digitalRead(SENSORS[i].pin);
    pulses[i]   = 0;
    target[i]   = 0;
    active[i]   = false;
    lastEdge[i] = 0;
  }
  Serial.print("Mega A ready, sensors: ");
  Serial.println(NUM_SENSORS);
}

void loop() {
  // ---- Count teeth on every sensor ----
  for (int i = 0; i < NUM_SENSORS; i++) {
    int now = digitalRead(SENSORS[i].pin);
    if (now == HIGH && last[i] == LOW && millis() - lastEdge[i] >= MIN_GAP_MS) {
      pulses[i]++;
      lastEdge[i] = millis();
      if (DEBUG && active[i]) {
        Serial.print("sensor "); Serial.print(SENSORS[i].id);
        Serial.print(" tooth "); Serial.println(pulses[i]);
      }
    }
    last[i] = now;

    // Target reached: tell Mega B once
    if (active[i] && pulses[i] >= target[i]) {
      Serial2.print("DONE "); Serial2.println(SENSORS[i].id);
      active[i] = false;
      Serial.print("DONE sensor "); Serial.println(SENSORS[i].id);
    }
  }

  // ---- Commands from Mega B ----
  while (Serial2.available()) {
    String cmd = Serial2.readStringUntil('\n');
    cmd.trim();
    handleCommand(cmd);
  }
}
