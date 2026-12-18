#include <Arduino.h>
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>
#include <BLE2902.h>
#include <Preferences.h>
#include <WiFi.h>
#include <ArduinoOTA.h>
#include <time.h>
#include <sys/time.h>

// --- BLE settings toward MELK Master Ambient Module ---
static const char *TARGET_MAC  = "be:16:85:00:62:25";
static const char *NAME_PREFIX = "MELK-";

static BLEUUID MELK_SERVICE_UUID((uint16_t)0xFFF0);
static BLEUUID MELK_CHAR_UUID((uint16_t)0xFFF3);

// --- BLE Server settings toward Android phone ---
static const char *SYNC_BLE_NAME         = "AutoLED-Sync";
static const char *SYNC_SERVICE_UUID     = "4fafc201-1fb5-459e-8fcc-c5c9c331914b";
static const char *SYNC_CMD_CHAR_UUID    = "beb5483e-36e1-4688-b7f5-ea07361b26a8";
static const char *SYNC_STATUS_CHAR_UUID = "beb5483e-36e1-4688-b7f5-ea07361b26a9";

// --- On-demand OTA Wi-Fi settings ---
static const char *OTA_AP_SSID       = "AutoLED-OTA";
static const char *OTA_AP_PASS       = "ota12345";   // min 8 chars
static const char *OTA_HOSTNAME      = "esp32-melk-led";
static const char *OTA_PASSWORD      = "ota1234";    // "" = no password
static const char *WIFI_STA_SSID     = "";           // optional home/hotspot SSID
static const char *WIFI_STA_PASS     = "";
static const uint32_t OTA_TIMEOUT_MS = 15UL * 60UL * 1000UL;

// --- ADC & Color thresholds ---
static const int ADC_PIN                  = 34;
static const uint32_t ADC_WINDOW_MS       = 200;   // non-blocking averaging window
static const int CONFIRM_READINGS         = 2;     // consecutive windows to confirm mode
static const uint32_t NO_COLOR_TIMEOUT_MS = 8000;  // 8s out-of-range -> smooth standby dim

// Amount of white mixed into A-mode Green (0x00 = pure green, 0x4A = ~29% white mix, 0x65 = lighter)
static const uint8_t A_MODE_WHITE_MIX     = 0x4A;

struct ColorRange {
  uint32_t minMv, maxMv;
  uint8_t r, g, b;
};

static const ColorRange COLORS[] = {
  {380, 470, 0xFF, 0x00, 0x00},                        // Red (D-mode)
  {580, 670, 0xCD, 0xCD, 0xCD},                        // White (N-mode)
  {720, 800, A_MODE_WHITE_MIX, 0xFF, A_MODE_WHITE_MIX} // Brighter Pastel Green (A-mode)
};
static const int NUM_COLORS = (int)(sizeof(COLORS) / sizeof(COLORS[0]));
static const int NO_COLOR   = -1;

// --- Animation & Master-Slave BLE pacing ---
static const uint32_t FRAME_INTERVAL_MS = 50;   // 20 Hz keeps master & slave strips in sync
static const uint16_t CROSSFADE_MS      = 700;  // smooth color / brightness transition duration
static const uint16_t WELCOME_DIP_MS    = 650;
static const uint16_t WELCOME_CREST_MS  = 900;
static const uint8_t  WELCOME_DIP_PCT   = 15;   // stays above slave turn-off threshold
static const uint16_t CALL_STAGE_MS     = 550;
static const uint8_t  CALL_DIP_PCT      = 18;

static const uint32_t BLE_SCAN_DURATION_S  = 1;
static const uint32_t BLE_SCAN_INTERVAL_MS = 3000;

// --- Config Flag Bits ---
static const uint8_t FLAG_WELCOME_SWEEP = 0x01;
static const uint8_t FLAG_AUTO_SUN      = 0x02;

// --- MELK BLE Client state ---
static BLEAdvertisedDevice *volatile foundDevice = nullptr;
static BLEClient *client = nullptr;
static BLERemoteCharacteristic *ledChar = nullptr;
static volatile bool melkConnected = false;
static bool welcomeSweepDone = false;

// --- Non-blocking ADC & Mode state ---
static uint64_t adcSum = 0;
static uint32_t adcCount = 0;
static uint32_t lastAdcWindowMs = 0;

static int candidate = NO_COLOR;
static int stableCount = 0;
static int activeColorIdx = NO_COLOR;
static int lastValidColorIdx = 1;  // fallback to White (index 1) if never stored

static uint32_t noColorStartMs = 0;
static bool inNoColorFallback = false;

// --- NVS Persistence state (wear-leveled) ---
static Preferences prefs;
static uint8_t savedNvsColorIdx = 1;
static uint8_t savedNvsBrightness = 100;
static uint32_t lastNvsStateCheckMs = 0;

// --- Phone BLE Server, Clock & Night Config ---
static BLECharacteristic *statusChar = nullptr;
static volatile bool phoneConnected = false;
static volatile bool needRestartAdv = false;
static volatile uint32_t phoneDisconnectMs = 0;

static bool timeSynced = false;
static uint16_t cfgNightStartMin = 20 * 60;  // 20:00 (1200)
static uint16_t cfgNightEndMin   = 6 * 60;   // 06:00 (360)
static uint8_t  cfgReductionPct  = 30;       // -30% at night -> 70% brightness
static uint8_t  cfgFlags         = FLAG_WELCOME_SWEEP | FLAG_AUTO_SUN;
static uint8_t  scheduledBrightness = 100;

// Thread-safe pending BLE command buffers
static volatile bool pendingTimeSync = false;
static volatile uint8_t rxHour = 0, rxMin = 0, rxSec = 0;

static volatile bool pendingConfigSave = false;
static volatile uint16_t rxNightStartMin = 1200, rxNightEndMin = 360;
static volatile uint8_t rxReduction = 30, rxFlags = FLAG_WELCOME_SWEEP | FLAG_AUTO_SUN;

static volatile bool pendingOtaToggle = false;
static volatile bool rxOtaEnable = false;

static volatile bool pendingCallPulse = false;
static volatile uint8_t rxPulseCount = 0;

// --- Unified Smooth Keyframe & Crossfade Engine ---
struct PctStage {
  uint8_t pct;
  uint16_t durationMs;
};

static const int MAX_STAGES = 12;
static PctStage stageQueue[MAX_STAGES];
static int stageHead = 0;
static int stageTail = 0;
static bool stageActive = false;

static uint8_t curR = 0xCD, curG = 0xCD, curB = 0xCD;
static uint8_t fromR = 0xCD, fromG = 0xCD, fromB = 0xCD;
static uint8_t goalR = 0xCD, goalG = 0xCD, goalB = 0xCD;
static uint32_t animStartMs = 0;
static uint16_t animDurationMs = 0;

static bool hasSentFrame = false;
static uint8_t lastSentR = 0, lastSentG = 0, lastSentB = 0;
static uint32_t lastFrameMs = 0;

// --- OTA state ---
static bool otaActive = false;
static bool otaInitialized = false;
static volatile bool otaInProgress = false;
static uint32_t otaActivatedMs = 0;

static uint32_t lastBleScanMs = 0;
static uint32_t lastClockCheckMs = 0;

// --- Helper functions ---
static uint8_t scaleChannel(uint8_t val, uint8_t pct) {
  return (uint8_t)(((uint16_t)val * pct + 50U) / 100U);
}

static int colorForMillivolts(uint32_t mv) {
  for (int i = 0; i < NUM_COLORS; i++) {
    if (mv >= COLORS[i].minMv && mv <= COLORS[i].maxMv) return i;
  }
  return NO_COLOR;
}

static const ColorRange &getActiveBaseColor() {
  if (activeColorIdx >= 0 && activeColorIdx < NUM_COLORS) {
    return COLORS[activeColorIdx];
  }
  if (lastValidColorIdx >= 0 && lastValidColorIdx < NUM_COLORS) {
    return COLORS[lastValidColorIdx];
  }
  return COLORS[1];
}

static uint8_t getEffectiveBrightnessPct() {
  uint8_t base = scheduledBrightness;
  if (inNoColorFallback) {
    uint8_t dimmed = (uint8_t)((base * 25U) / 100U);
    return (dimmed < 15U) ? 15U : dimmed;
  }
  return base;
}

static void clearStages() {
  stageHead = 0;
  stageTail = 0;
  stageActive = false;
}

static void pushStage(uint8_t pct, uint16_t durationMs) {
  int nextTail = (stageTail + 1) % MAX_STAGES;
  if (nextTail == stageHead) return;
  stageQueue[stageTail] = { pct, durationMs };
  stageTail = nextTail;
}

static void beginTransitionTo(uint8_t r, uint8_t g, uint8_t b, uint16_t durationMs) {
  fromR = curR;
  fromG = curG;
  fromB = curB;
  goalR = r;
  goalG = g;
  goalB = b;
  animStartMs = millis();
  animDurationMs = durationMs;
}

static bool popNextStage() {
  if (stageHead == stageTail) {
    stageActive = false;
    return false;
  }
  PctStage st = stageQueue[stageHead];
  stageHead = (stageHead + 1) % MAX_STAGES;
  stageActive = true;

  const ColorRange &c = getActiveBaseColor();
  beginTransitionTo(
    scaleChannel(c.r, st.pct),
    scaleChannel(c.g, st.pct),
    scaleChannel(c.b, st.pct),
    st.durationMs
  );
  return true;
}

// --- BLE Callbacks ---
class ScanCallbacks : public BLEAdvertisedDeviceCallbacks {
  void onResult(BLEAdvertisedDevice dev) override {
    if (foundDevice) return;
    bool match;
    if (TARGET_MAC[0]) {
      match = strcasecmp(dev.getAddress().toString().c_str(), TARGET_MAC) == 0;
    } else {
      match = dev.haveName() &&
              strncmp(dev.getName().c_str(), NAME_PREFIX, strlen(NAME_PREFIX)) == 0;
    }
    if (!match) return;
    BLEDevice::getScan()->stop();
    foundDevice = new BLEAdvertisedDevice(dev);
  }
};

class MelkClientCallbacks : public BLEClientCallbacks {
  void onConnect(BLEClient *) override {}
  void onDisconnect(BLEClient *) override { melkConnected = false; }
};

class PhoneServerCallbacks : public BLEServerCallbacks {
  void onConnect(BLEServer *) override {
    phoneConnected = true;
  }
  void onDisconnect(BLEServer *) override {
    phoneConnected = false;
    phoneDisconnectMs = millis();
    needRestartAdv = true;
  }
};

class PhoneCmdCallbacks : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic *chr) override {
    uint8_t *data = chr->getData();
    size_t len = chr->getLength();
    if (!data || len < 2) return;

    switch (data[0]) {
      case 0x01:  // [0x01, hour, min, sec]
        if (len >= 4 && data[1] < 24 && data[2] < 60 && data[3] < 60) {
          rxHour = data[1];
          rxMin  = data[2];
          rxSec  = data[3];
          pendingTimeSync = true;
        }
        break;

      case 0x02:  // [0x02, startHi, startLo, endHi, endLo, reductionPct, flags]
        if (len >= 7) {
          uint16_t sMin = ((uint16_t)data[1] << 8) | data[2];
          uint16_t eMin = ((uint16_t)data[3] << 8) | data[4];
          if (sMin < 1440 && eMin < 1440 && data[5] <= 85) {
            rxNightStartMin = sMin;
            rxNightEndMin   = eMin;
            rxReduction     = data[5];
            rxFlags         = data[6];
            pendingConfigSave = true;
          }
        }
        break;

      case 0x03:  // [0x03, 1=enable OTA / 0=disable OTA]
        rxOtaEnable = (data[1] != 0);
        pendingOtaToggle = true;
        break;

      case 0x04:  // [0x04, pulseCount (0 = cancel, 1..5 = pulses)]
        rxPulseCount = (data[1] > 5) ? 5 : data[1];
        pendingCallPulse = true;
        break;
    }
  }
};

// --- Time & Schedule Logic ---
static void setInternalClock(uint8_t h, uint8_t m, uint8_t s) {
  struct tm t = {};
  t.tm_year = 2026 - 1900;
  t.tm_mon  = 0;
  t.tm_mday = 1;
  t.tm_hour = h;
  t.tm_min  = m;
  t.tm_sec  = s;
  time_t epoch = mktime(&t);
  struct timeval tv = { epoch, 0 };
  settimeofday(&tv, nullptr);
  timeSynced = true;
}

static void getInternalTime(uint8_t &hOut, uint8_t &mOut) {
  if (!timeSynced) {
    hOut = 0;
    mOut = 0;
    return;
  }
  time_t now = time(nullptr);
  struct tm ti;
  localtime_r(&now, &ti);
  hOut = (uint8_t)ti.tm_hour;
  mOut = (uint8_t)ti.tm_min;
}

static bool isNightTimeMinutes(uint16_t curMin, uint16_t startMin, uint16_t endMin) {
  if (startMin == endMin) return false;
  if (startMin > endMin) {
    return (curMin >= startMin) || (curMin < endMin);  // e.g. 16:00 -> 07:15
  }
  return (curMin >= startMin) && (curMin < endMin);
}

static uint8_t computeScheduledBrightness() {
  if (!timeSynced) return 100;
  uint8_t h = 0, m = 0;
  getInternalTime(h, m);
  uint16_t curMin = (uint16_t)h * 60U + m;
  if (isNightTimeMinutes(curMin, cfgNightStartMin, cfgNightEndMin)) {
    return (uint8_t)(100U - cfgReductionPct);
  }
  return 100;
}

static void updateStatusCharacteristic(bool notifyPhone) {
  if (!statusChar) return;
  uint8_t h = 0, m = 0;
  getInternalTime(h, m);

  uint8_t statusFlags = (cfgFlags & (FLAG_WELCOME_SWEEP | FLAG_AUTO_SUN));
  if (otaActive)     statusFlags |= 0x04;
  if (melkConnected) statusFlags |= 0x08;

  uint8_t pkt[10] = {
    (uint8_t)(timeSynced ? 1 : 0),
    h,
    m,
    (uint8_t)((cfgNightStartMin >> 8) & 0xFF),
    (uint8_t)(cfgNightStartMin & 0xFF),
    (uint8_t)((cfgNightEndMin >> 8) & 0xFF),
    (uint8_t)(cfgNightEndMin & 0xFF),
    cfgReductionPct,
    statusFlags,
    getEffectiveBrightnessPct()
  };
  statusChar->setValue(pkt, sizeof(pkt));
  if (notifyPhone && phoneConnected) {
    statusChar->notify();
  }
}

// --- OTA Wi-Fi Management ---
static void startOtaWiFi() {
  if (otaActive) return;

  if (WIFI_STA_SSID[0] != ' ') {
    WiFi.mode(WIFI_AP_STA);
    WiFi.begin(WIFI_STA_SSID, WIFI_STA_PASS);
  } else {
    WiFi.mode(WIFI_AP);
  }
  WiFi.softAP(OTA_AP_SSID, OTA_AP_PASS);

  if (!otaInitialized) {
    ArduinoOTA.setHostname(OTA_HOSTNAME);
    if (OTA_PASSWORD[0] != ' ') {
      ArduinoOTA.setPassword(OTA_PASSWORD);
    }
    ArduinoOTA.onStart([]() {
      otaInProgress = true;
      BLEDevice::getScan()->stop();
      if (client && melkConnected) {
        client->disconnect();
      }
    });
    ArduinoOTA.onEnd([]() { otaInProgress = false; });
    ArduinoOTA.onError([](ota_error_t) { otaInProgress = false; });
    otaInitialized = true;
  }

  ArduinoOTA.begin();
  otaActive = true;
  otaActivatedMs = millis();
  Serial.print("OTA AP active, IP: ");
  Serial.println(WiFi.softAPIP());
}

static void stopOtaWiFi() {
  if (!otaActive) return;
  ArduinoOTA.end();
  WiFi.softAPdisconnect(true);
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  otaActive = false;
  otaInProgress = false;
}

// --- MELK Connection & Welcome Sweep Trigger ---
static bool connectToMelk(BLEAdvertisedDevice *dev) {
  if (!client) {
    client = BLEDevice::createClient();
    client->setClientCallbacks(new MelkClientCallbacks());
  }
  if (!client->connect(dev)) return false;
  BLERemoteService *svc = client->getService(MELK_SERVICE_UUID);
  ledChar = svc ? svc->getCharacteristic(MELK_CHAR_UUID) : nullptr;
  if (!ledChar) {
    client->disconnect();
    return false;
  }

  melkConnected = true;
  hasSentFrame = false;
  clearStages();

  if (!welcomeSweepDone) {
    welcomeSweepDone = true;
    // Start seamlessly from the color & brightness the MELK master module already restored on boot
    const ColorRange &prevC = COLORS[savedNvsColorIdx < NUM_COLORS ? savedNvsColorIdx : 1];
    curR = scaleChannel(prevC.r, savedNvsBrightness);
    curG = scaleChannel(prevC.g, savedNvsBrightness);
    curB = scaleChannel(prevC.b, savedNvsBrightness);
    fromR = goalR = curR;
    fromG = goalG = curG;
    fromB = goalB = curB;
    animDurationMs = 0;

    if (cfgFlags & FLAG_WELCOME_SWEEP) {
      pushStage(WELCOME_DIP_PCT, WELCOME_DIP_MS);
      pushStage(100, WELCOME_CREST_MS);
      popNextStage();
    }
  } else {
    // Mid-drive reconnect: restore active target smoothly without repeating welcome sweep
    const ColorRange &c = getActiveBaseColor();
    uint8_t pct = getEffectiveBrightnessPct();
    curR = goalR = scaleChannel(c.r, pct);
    curG = goalG = scaleChannel(c.g, pct);
    curB = goalB = scaleChannel(c.b, pct);
    animDurationMs = 0;
  }

  updateStatusCharacteristic(true);
  return true;
}

static void sendMelkRgbPacket(uint8_t r, uint8_t g, uint8_t b) {
  if (!melkConnected || !ledChar) return;
  uint8_t pkt[9] = {0x7E, 0x07, 0x05, 0x03, r, g, b, 0x10, 0xEF};
  ledChar->writeValue(pkt, sizeof(pkt), false);
  lastSentR = r;
  lastSentG = g;
  lastSentB = b;
  hasSentFrame = true;
}

// --- Non-blocking ADC Sampler ---
static void sampleAdcNonBlocking(uint32_t nowMs) {
  adcSum += analogReadMilliVolts(ADC_PIN);
  adcCount++;

  if (nowMs - lastAdcWindowMs < ADC_WINDOW_MS) return;

  uint32_t avgMv = adcCount ? (uint32_t)(adcSum / adcCount) : 0;
  adcSum = 0;
  adcCount = 0;
  lastAdcWindowMs = nowMs;

  int c = colorForMillivolts(avgMv);
  if (c != candidate) {
    candidate = c;
    stableCount = 0;
  }
  if (stableCount < CONFIRM_READINGS) stableCount++;

  if (stableCount >= CONFIRM_READINGS) {
    if (candidate != NO_COLOR) {
      noColorStartMs = 0;
      inNoColorFallback = false;
      activeColorIdx = candidate;
      lastValidColorIdx = candidate;
    } else {
      activeColorIdx = NO_COLOR;
      if (noColorStartMs == 0) {
        noColorStartMs = nowMs;
      } else if (!inNoColorFallback && (nowMs - noColorStartMs >= NO_COLOR_TIMEOUT_MS)) {
        inNoColorFallback = true;
      }
    }
  }
}

// --- Animation Renderer (20 Hz smoothstep) ---
static void updateLightingAnimation(uint32_t nowMs) {
  if (!melkConnected) return;
  if (nowMs - lastFrameMs < FRAME_INTERVAL_MS) return;
  lastFrameMs = nowMs;

  // Step active transition
  if (animDurationMs > 0) {
    uint32_t elapsed = nowMs - animStartMs;
    if (elapsed >= animDurationMs) {
      curR = goalR;
      curG = goalG;
      curB = goalB;
      animDurationMs = 0;
    } else {
      float t = (float)elapsed / (float)animDurationMs;
      float s = t * t * (3.0f - 2.0f * t);  // smoothstep easing
      curR = (uint8_t)((float)fromR + ((float)goalR - (float)fromR) * s + 0.5f);
      curG = (uint8_t)((float)fromG + ((float)goalG - (float)fromG) * s + 0.5f);
      curB = (uint8_t)((float)fromB + ((float)goalB - (float)fromB) * s + 0.5f);
    }
  }

  // Advance queued stages (Welcome Sweep or Incoming Call Pulse)
  if (stageActive && animDurationMs == 0) {
    popNextStage();
  }

  // When no special sequence is running, track the normal target RGB with smooth crossfading
  if (!stageActive) {
    const ColorRange &c = getActiveBaseColor();
    uint8_t pct = getEffectiveBrightnessPct();
    uint8_t wantR = scaleChannel(c.r, pct);
    uint8_t wantG = scaleChannel(c.g, pct);
    uint8_t wantB = scaleChannel(c.b, pct);

    if (wantR != goalR || wantG != goalG || wantB != goalB) {
      beginTransitionTo(wantR, wantG, wantB, CROSSFADE_MS);
    } else if (animDurationMs == 0) {
      curR = wantR;
      curG = wantG;
      curB = wantB;
    }
  }

  if (!hasSentFrame || curR != lastSentR || curG != lastSentG || curB != lastSentB) {
    sendMelkRgbPacket(curR, curG, curB);
  }
}

// --- Persist last active color & brightness to NVS (throttled to protect Flash) ---
static void persistLastStateIfNeeded(uint32_t nowMs) {
  if (nowMs - lastNvsStateCheckMs < 5000) return;
  lastNvsStateCheckMs = nowMs;

  uint8_t colToSave = (uint8_t)((lastValidColorIdx >= 0 && lastValidColorIdx < NUM_COLORS)
                                  ? lastValidColorIdx : 1);
  uint8_t brToSave = getEffectiveBrightnessPct();

  if (colToSave != savedNvsColorIdx) {
    savedNvsColorIdx = colToSave;
    prefs.putUChar("lastCol", savedNvsColorIdx);
  }
  if (brToSave != savedNvsBrightness) {
    savedNvsBrightness = brToSave;
    prefs.putUChar("lastBr", savedNvsBrightness);
  }
}

static void processPhoneCommands() {
  bool changed = false;

  if (pendingTimeSync) {
    pendingTimeSync = false;
    setInternalClock(rxHour, rxMin, rxSec);
    changed = true;
  }

  if (pendingConfigSave) {
    pendingConfigSave = false;
    cfgNightStartMin = rxNightStartMin;
    cfgNightEndMin   = rxNightEndMin;
    cfgReductionPct  = rxReduction;
    cfgFlags         = rxFlags;
    prefs.putUShort("nStartM", cfgNightStartMin);
    prefs.putUShort("nEndM",   cfgNightEndMin);
    prefs.putUChar("nRed",     cfgReductionPct);
    prefs.putUChar("flags",    cfgFlags);
    changed = true;
  }

  if (pendingOtaToggle) {
    pendingOtaToggle = false;
    if (rxOtaEnable) startOtaWiFi();
    else stopOtaWiFi();
    changed = true;
  }

  if (pendingCallPulse) {
    pendingCallPulse = false;
    uint8_t count = rxPulseCount;
    clearStages();
    if (count > 0 && melkConnected) {
      for (uint8_t i = 0; i < count; i++) {
        pushStage(CALL_DIP_PCT, CALL_STAGE_MS);
        pushStage(100, CALL_STAGE_MS);
      }
      popNextStage();
    }
  }

  if (changed) {
    scheduledBrightness = computeScheduledBrightness();
    updateStatusCharacteristic(true);
  }
}

void setup() {
  Serial.begin(115200);
  WiFi.mode(WIFI_OFF);

  analogSetPinAttenuation(ADC_PIN, ADC_11db);

  prefs.begin("autoled", false);
  cfgNightStartMin   = prefs.getUShort("nStartM", 20 * 60);
  cfgNightEndMin     = prefs.getUShort("nEndM",   6 * 60);
  cfgReductionPct    = prefs.getUChar("nRed",     30);
  cfgFlags           = prefs.getUChar("flags",    FLAG_WELCOME_SWEEP | FLAG_AUTO_SUN);
  savedNvsColorIdx   = prefs.getUChar("lastCol",  1);
  savedNvsBrightness = prefs.getUChar("lastBr",   100);
  if (savedNvsColorIdx >= NUM_COLORS) savedNvsColorIdx = 1;
  lastValidColorIdx = savedNvsColorIdx;

  // Quick 60 ms boot ADC sample so active mode is already known when MELK connects
  uint64_t bootSum = 0;
  uint32_t bootCnt = 0;
  uint32_t bootStart = millis();
  while (millis() - bootStart < 60) {
    bootSum += analogReadMilliVolts(ADC_PIN);
    bootCnt++;
  }
  if (bootCnt > 0) {
    int bootCol = colorForMillivolts((uint32_t)(bootSum / bootCnt));
    if (bootCol != NO_COLOR) {
      candidate = bootCol;
      stableCount = CONFIRM_READINGS;
      activeColorIdx = bootCol;
      lastValidColorIdx = bootCol;
    }
  }

  BLEDevice::init(SYNC_BLE_NAME);

  // 1. BLE GATT Server for Android phone
  BLEServer *server = BLEDevice::createServer();
  server->setCallbacks(new PhoneServerCallbacks());
  BLEService *syncService = server->createService(SYNC_SERVICE_UUID);

  BLECharacteristic *cmdChar = syncService->createCharacteristic(
    SYNC_CMD_CHAR_UUID,
    BLECharacteristic::PROPERTY_WRITE | BLECharacteristic::PROPERTY_WRITE_NR
  );
  cmdChar->setCallbacks(new PhoneCmdCallbacks());

  statusChar = syncService->createCharacteristic(
    SYNC_STATUS_CHAR_UUID,
    BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_NOTIFY
  );
  statusChar->addDescriptor(new BLE2902());

  syncService->start();
  updateStatusCharacteristic(false);

  BLEAdvertising *adv = BLEDevice::getAdvertising();
  adv->addServiceUUID(SYNC_SERVICE_UUID);
  adv->setScanResponse(true);
  adv->setMinPreferred(0x06);
  BLEDevice::startAdvertising();

  // 2. BLE Scanner for MELK Master Controller
  BLEScan *scan = BLEDevice::getScan();
  scan->setAdvertisedDeviceCallbacks(new ScanCallbacks());
  scan->setInterval(100);
  scan->setWindow(80);
  scan->setActiveScan(true);

  lastAdcWindowMs = millis();
  lastBleScanMs = millis() - BLE_SCAN_INTERVAL_MS;
}

void loop() {
  processPhoneCommands();

  uint32_t nowMs = millis();

  if (needRestartAdv && (nowMs - phoneDisconnectMs >= 250)) {
    needRestartAdv = false;
    BLEDevice::startAdvertising();
  }

  if (otaActive) {
    ArduinoOTA.handle();
    if (otaInProgress) {
      delay(1);
      return;
    }
    if (nowMs - otaActivatedMs >= OTA_TIMEOUT_MS) {
      stopOtaWiFi();
      updateStatusCharacteristic(true);
    }
  }

  sampleAdcNonBlocking(nowMs);

  if (nowMs - lastClockCheckMs >= 1000) {
    lastClockCheckMs = nowMs;
    scheduledBrightness = computeScheduledBrightness();
    updateStatusCharacteristic(false);
  }

  if (!melkConnected) {
    if (!foundDevice && (nowMs - lastBleScanMs >= BLE_SCAN_INTERVAL_MS)) {
      lastBleScanMs = nowMs;
      BLEDevice::getScan()->start(BLE_SCAN_DURATION_S, false);
      BLEDevice::getScan()->clearResults();
    }

    if (foundDevice) {
      BLEAdvertisedDevice *dev = foundDevice;
      foundDevice = nullptr;
      connectToMelk(dev);
      delete dev;
      lastBleScanMs = millis();
    }

    delay(5);
    return;
  }

  updateLightingAnimation(nowMs);
  persistLastStateIfNeeded(nowMs);

  delay(1);
}
