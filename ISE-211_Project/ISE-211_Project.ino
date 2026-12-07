#include <DHT.h>
#include <esp_random.h>

// DHT11 DATA pin (D13)
#define DHTPIN 15
// Sensor type: DHT11
#define DHTTYPE DHT11

// Initialize DHT sensor object
DHT dht(DHTPIN, DHTTYPE);

// ---- Settings ----
const uint32_t CONNECTED_READ_INTERVAL_MS    = 2000;   // While the computer is listening
const uint32_t DISCONNECTED_READ_INTERVAL_MS = 60000;  // While readings are being buffered
const uint32_t HOST_TIMEOUT_MS   = 5000;
const uint32_t ACK_TIMEOUT_MS    = 3000;
const uint32_t READINGS_PER_LINE = 64;

// Each reading takes 8 bytes times 16384 readings = 128 KB
// Storing every 60 seconds: 16384 * 60 s = 11.38 days
const uint32_t MAX_READINGS = 16384;

// ---- Reading buffer (ring buffer) ----
struct Reading {
  uint32_t ms;
  int16_t  tempCenti;
  uint16_t humCenti;
};
static_assert(sizeof(Reading) == 8, "Reading should pack into 8 bytes");
const int16_t INVALID_READING = INT16_MIN;

Reading  buffer[MAX_READINGS];
uint32_t oldest    = 0;  // Index of the oldest stored reading
uint32_t stored    = 0;  // Number of stored readings
uint32_t oldestSeq = 1;  // Sequence number of buffer[oldest]

// ---- State ----
uint32_t bootId;
uint32_t lastReadMs    = 0;
uint32_t lastHostMsgMs = 0;
bool     hostSeen      = false;
bool     waitingForAck = false;
uint32_t sentAtMs      = 0;

char   rxLine[48];
size_t rxLen      = 0;
bool   rxOverflow = false;
char   txLine[READINGS_PER_LINE * 40 + 32];

bool hostConnected(uint32_t now) {
  return hostSeen && (now - lastHostMsgMs < HOST_TIMEOUT_MS);
}

void storeReading(uint32_t ms, float temperature, float humidity) {
  if (stored == MAX_READINGS) {
    // Full: drop the oldest reading
    oldest = (oldest + 1) % MAX_READINGS;
    stored--;
    oldestSeq++;
  }

  Reading& r = buffer[(oldest + stored) % MAX_READINGS];
  r.ms = ms;
  if (isnan(temperature) || isnan(humidity)) {
    // Keep failed reads too, so the computer knows about them
    r.tempCenti = INVALID_READING;
    r.humCenti  = 0;
  } else {
    long t = lroundf(temperature * 100.0f);
    long h = lroundf(humidity * 100.0f);
    if (t < -32767) t = -32767;
    if (t >  32767) t =  32767;
    if (h < 0)      h = 0;
    if (h > 65535)  h = 65535;
    r.tempCenti = (int16_t)t;
    r.humCenti  = (uint16_t)h;
  }
  stored++;
}

// Delete every stored reading with a sequence number <= seq
void deleteThrough(uint32_t seq) {
  if (stored == 0 || seq < oldestSeq) return;
  uint32_t n = seq - oldestSeq + 1;
  if (n > stored) n = stored;
  oldest = (oldest + n) % MAX_READINGS;
  stored -= n;
  oldestSeq += n;
}

void handleHostLine(const char* line) {
  unsigned long ackBoot = 0, ackSeq = 0;
  bool isAck  = sscanf(line, "ACK %lx %lu", &ackBoot, &ackSeq) == 2;
  bool isPing = strcmp(line, "PING") == 0;
  // Ignore anything else, so line noise can't look like a computer
  if (!isAck && !isPing) return;

  uint32_t now = millis();
  if (!hostConnected(now)) {
    // The computer just (re)appeared: forget any unanswered batch and start sending
    waitingForAck = false;
    Serial.printf("Info: Computer connected, %lu readings buffered\n", (unsigned long)stored);
  }
  hostSeen = true;
  lastHostMsgMs = now;

  if (isAck) {
    if (ackBoot == bootId) deleteThrough(ackSeq);
    waitingForAck = false;
  }
}

void readHostInput() {
  while (Serial.available() > 0) {
    char c = (char)Serial.read();
    if (c == '\r') continue;
    if (c == '\n') {
      rxLine[rxLen] = '\0';
      if (rxLen > 0 && !rxOverflow) handleHostLine(rxLine);
      rxLen = 0;
      rxOverflow = false;
    } else if (rxLen < sizeof(rxLine) - 1) {
      rxLine[rxLen++] = c;
    } else {
      rxOverflow = true;  // Too long: throw the line away
    }
  }
}

// Send the oldest stored readings (up to READINGS_PER_LINE) as one line
void sendBatch() {
  uint32_t n = stored < READINGS_PER_LINE ? stored : READINGS_PER_LINE;
  // Header: boot id, current millis(), and how many readings are still waiting
  // after this line (0 = the computer has caught up)
  size_t len = snprintf(txLine, sizeof(txLine), "%08lX,%lu,%lu", (unsigned long)bootId,
                        (unsigned long)millis(), (unsigned long)(stored - n));

  for (uint32_t i = 0; i < n; i++) {
    const Reading& r = buffer[(oldest + i) % MAX_READINGS];
    unsigned long seq = oldestSeq + i;
    size_t room = sizeof(txLine) - len;
    int w;
    if (r.tempCenti == INVALID_READING) {
      w = snprintf(txLine + len, room, ";%lu,%lu,nan,nan", seq, (unsigned long)r.ms);
    } else {
      w = snprintf(txLine + len, room, ";%lu,%lu,%.2f,%.2f", seq, (unsigned long)r.ms,
                   r.tempCenti / 100.0, r.humCenti / 100.0);
    }
    if (w < 0 || (size_t)w >= room) break;  // Out of room (shouldn't happen)
    len += w;
  }

  uint8_t checksum = 0;
  for (size_t i = 0; i < len; i++) checksum ^= (uint8_t)txLine[i];

  Serial.print("Data: ");
  Serial.write((const uint8_t*)txLine, len);
  Serial.printf("*%02X\n", checksum);

  waitingForAck = true;
  sentAtMs = millis();
}

void setup() {
  // Initialize Serial connection
  Serial.begin(115200);
  delay(1000); // Wait for serial to start

  // Initialize the sensor
  dht.begin();

  bootId = esp_random();
  lastReadMs = millis();
  Serial.printf("Info: Started, room for %lu readings (%lu KB), free heap %lu bytes\n",
                (unsigned long)MAX_READINGS, (unsigned long)(sizeof(buffer) / 1024),
                (unsigned long)ESP.getFreeHeap());
}

void loop() {
  readHostInput();

  uint32_t now = millis();

  // Read every 2 s while the computer is listening, and every 60 s while it's
  // away so the buffer lasts longer. Failed reads are stored as invalid.
  uint32_t interval = hostConnected(now) ? CONNECTED_READ_INTERVAL_MS : DISCONNECTED_READ_INTERVAL_MS;
  if (now - lastReadMs >= interval) {
    lastReadMs = now;
    // Force a fresh read. The library refuses to read again within 2000 ms and
    // hands back the previous result instead, and our 2000 ms timer can land a
    // millisecond short of that. Our own timer already keeps reads far enough apart.
    dht.read(true);
    float humidity = dht.readHumidity();  // These two use the result read just above
    float temperature = dht.readTemperature();
    storeReading(now, temperature, humidity);
  }

  // No ACK in time: send the batch again
  if (waitingForAck && now - sentAtMs >= ACK_TIMEOUT_MS) {
    waitingForAck = false;
  }

  // Send only while the computer is listening; otherwise keep buffering
  if (hostConnected(now) && !waitingForAck && stored > 0) {
    sendBatch();
  }
}
