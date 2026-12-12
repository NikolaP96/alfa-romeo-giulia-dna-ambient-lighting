#include <Arduino.h>
#include <BLEDevice.h>

// Prazan string "" = trazi bilo koji uredjaj cije ime pocinje sa NAME_PREFIX
static const char *TARGET_MAC  = "be:16:85:00:62:25";
static const char *NAME_PREFIX = "MELK-";

static BLEUUID SERVICE_UUID((uint16_t)0xFFF0);
static BLEUUID CHAR_UUID((uint16_t)0xFFF3);

static const int ADC_PIN = 34;
static const uint32_t ADC_WINDOW_MS = 200;  // jedno merenje = prosek preko ovog prozora
static const int CONFIRM_READINGS = 2;      // isti opseg toliko merenja zaredom pre promene boje

struct ColorRange {
  uint32_t minMv, maxMv;
  uint8_t r, g, b;
};

static const ColorRange COLORS[] = {
  {380, 470, 0xFF, 0x00, 0x00},  // crveno
  {580, 670, 0xCD, 0xCD, 0xCD},  // belo (ista vrednost kao u aplikaciji)
  {720, 800, 0x00, 0xFF, 0x00},  // zeleno
};
static const int NO_COLOR = -1;

static BLEAdvertisedDevice *volatile foundDevice = nullptr;
static BLEClient *client = nullptr;
static BLERemoteCharacteristic *ledChar = nullptr;
static volatile bool connected = false;

static int sentColor = NO_COLOR;  // poslednja boja poslata kontroleru
static int candidate = NO_COLOR;  // opseg iz poslednjeg merenja
static int stableCount = 0;

class ScanCallbacks : public BLEAdvertisedDeviceCallbacks {
  void onResult(BLEAdvertisedDevice dev) {
    if (foundDevice) return;
    bool match;
    if (TARGET_MAC[0]) {
      match = strcasecmp(dev.getAddress().toString().c_str(), TARGET_MAC) == 0;
    } else {
      match = dev.haveName() && strncmp(dev.getName().c_str(), NAME_PREFIX, strlen(NAME_PREFIX)) == 0;
    }
    if (!match) return;
    BLEDevice::getScan()->stop();
    foundDevice = new BLEAdvertisedDevice(dev);
  }
};

class ClientCallbacks : public BLEClientCallbacks {
  void onConnect(BLEClient *) {}
  void onDisconnect(BLEClient *) { connected = false; }
};

static bool connectToDevice(BLEAdvertisedDevice *dev) {
  if (!client) {
    client = BLEDevice::createClient();
    client->setClientCallbacks(new ClientCallbacks());
  }
  if (!client->connect(dev)) return false;
  BLERemoteService *svc = client->getService(SERVICE_UUID);
  ledChar = svc ? svc->getCharacteristic(CHAR_UUID) : nullptr;
  if (!ledChar) {
    client->disconnect();
    return false;
  }
  connected = true;
  return true;
}

static uint32_t readAvgMillivolts() {
  uint32_t sum = 0, count = 0;
  uint32_t start = millis();
  while (millis() - start < ADC_WINDOW_MS) {
    sum += analogReadMilliVolts(ADC_PIN);
    count++;
  }
  return sum / count;
}

static int colorForMillivolts(uint32_t mv) {
  for (int i = 0; i < (int)(sizeof(COLORS) / sizeof(COLORS[0])); i++) {
    if (mv >= COLORS[i].minMv && mv <= COLORS[i].maxMv) return i;
  }
  return NO_COLOR;
}

static void writeColor(const ColorRange &c) {
  uint8_t pkt[9] = {0x7E, 0x07, 0x05, 0x03, c.r, c.g, c.b, 0x10, 0xEF};
  ledChar->writeValue(pkt, sizeof(pkt), false);  // write without response, kao aplikacija
}

void setup() {
  analogSetPinAttenuation(ADC_PIN, ADC_11db);  // ista podesavanja kao kad su mereni pragovi

  BLEDevice::init("");
  BLEScan *scan = BLEDevice::getScan();
  scan->setAdvertisedDeviceCallbacks(new ScanCallbacks());
  scan->setInterval(100);
  scan->setWindow(99);
  scan->setActiveScan(true);
}

void loop() {
  if (!connected) {
    sentColor = NO_COLOR;  // posle ponovnog povezivanja boja se salje iznova
    if (!foundDevice) {
      // Blokira najvise 5 s, prekida se cim se uredjaj pronadje
      BLEDevice::getScan()->start(5, false);
      BLEDevice::getScan()->clearResults();
    }
    if (foundDevice) {
      BLEAdvertisedDevice *dev = foundDevice;
      connectToDevice(dev);
      // Posle prekida/neuspeha uvek ponovo skeniraj pre povezivanja
      foundDevice = nullptr;
      delete dev;
      if (!connected) delay(1000);
    }
    return;
  }

  int c = colorForMillivolts(readAvgMillivolts());
  if (c != candidate) {
    candidate = c;
    stableCount = 0;
  }
  if (stableCount < CONFIRM_READINGS) stableCount++;
  if (stableCount >= CONFIRM_READINGS && candidate != NO_COLOR && candidate != sentColor) {
    writeColor(COLORS[candidate]);
    sentColor = candidate;
  }

  delay(1);  // kratko prepusti CPU ostalim taskovima (watchdog)
}
