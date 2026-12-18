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

// --- ADC & Giulia DNA Color thresholds ---
static const int ADC_PIN                  = 34;
static const uint32_t ADC_WINDOW_MS       = 200;   // non-blocking averaging window
static const int CONFIRM_READINGS         = 2;     // consecutive windows to confirm mode
static const uint32_t NO_COLOR_TIMEOUT_MS = 8000;  // 8s out-of-range -> standby dim

struct ColorRange {
  uint32_t minMv, maxMv;
  uint8_t r, g, b;
};

// COLORS[2] (A-mode) defaults to Giulia warm lime-chartreuse (#96FF06) and can be fine-tuned via BLE
static ColorRange COLORS[] = {
  {380, 470, 0xFF, 0x00, 0x00},  // Red (D - Dynamic)
  {580, 670, 0xCD, 0xCD, 0xCD},  // White (N - Natural)
  {720, 800, 0x96, 0xFF, 0x06}   // Chartreuse / Lime Green (A - Advanced Efficiency)
};
static const int NUM_COLORS = (int)(sizeof(COLORS) / sizeof(COLORS[0]));
static const int NO_COLOR   = -1;

// --- Pacing constants (well-spaced for MELK master -> slave RF sync) ---
static const uint32_t MELK_CMD_GAP_MS      = 65;   // gap between speed & effect setup packets
static const uint32_t CALL_PULSE_STEP_MS   = 480;  // slow, clean pulse pacing for wireless slaves
static const uint8_t  CALL_PULSE_LOW_PCT   = 20;
static const uint32_t COLOR_PREVIEW_MS     = 3500;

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
static bool welcomeDoneThisBoot = false;

// --- Non-blocking ADC & Mode state ---
static uint64_t adcSum = 0;
static uint32_t adcCount = 0;
static uint32_t lastAdcWindowMs = 0;

static int candidate = NO_COLOR;
static int stableCount = 0;
static int activeColorIdx = NO_COLOR;
static int lastValidColorIdx = 1;  // fallback to White (N) if never stored

static uint32_t noColorStartMs = 0;
static bool inNoColorFallback = false;

// --- NVS Persistence ---
static Preferences prefs;
static uint8_t savedNvsColorIdx = 1;
static uint32_t lastNvsSaveCheckMs = 0;

// --- Phone BLE Server, Clock, Night & Welcome Animation Settings ---
static BLECharacteristic *statusChar = nullptr;
static volatile bool phoneConnected = false;
static volatile bool needRestartAdv = false;
static volatile uint32_t phoneDisconnectMs = 0;

static bool timeSynced = false;
static uint16_t cfgNightStartMin    = 20 * 60;  // 20:00
static uint16_t cfgNightEndMin      = 6 * 60;   // 06:00
static uint8_t  cfgReductionPct     = 30;       // -30% at night -> 70% output
static uint8_t  cfgFlags            = FLAG_WELCOME_SWEEP | FLAG_AUTO_SUN;
static uint8_t  scheduledBrightness = 100;

// Hardware addressable welcome animation parameters (stored in NVS)
static uint8_t cfgWelcomeEffectId  = 0x01;  // MELK effect ID (0x01..0xE9 or 0x80..0x9C)
static uint8_t cfgWelcomeGroup     = 0x03;  // 0x03 = Magic Lantern/OA, 0x06 = Symphony scene
static uint8_t cfgWelcomeSpeed     = 75;    // 1..100%
static uint8_t cfgWelcomeDurTenths = 30;    // 30 = 3.0 seconds

// --- Non-blocking Hardware Welcome Sequencer ---
enum WelcomePhase {
  WELCOME_IDLE = 0,
  WELCOME_SEND_SPEED,
  WELCOME_SEND_EFFECT,
  WELCOME_RUNNING_HW
};

static WelcomePhase welcomePhase = WELCOME_IDLE;
static uint32_t welcomeStepMs = 0;

// --- Non-blocking Incoming Call Pulse & Live Color Preview ---
static uint8_t callStepsRemaining = 0;  // even = low dip, odd = 100% peak
static uint32_t lastCallStepMs = 0;
static uint32_t previewAModeUntilMs = 0;

// --- Last static RGB frame tracker (prevents duplicate BLE writes) ---
static bool forceStaticSend = true;
static uint8_t lastSentR = 0, lastSentG = 0, lastSentB = 0;

// --- Thread-safe pending BLE command buffers ---
static volatile bool pendingTimeSync = false;
static volatile uint8_t rxHour = 0, rxMin = 0, rxSec = 0;

static volatile bool pendingConfigSave = false;
static volatile uint16_t rxNightStartMin = 1200, rxNightEndMin = 360;
static volatile uint8_t rxReduction = 30, rxFlags = FLAG_WELCOME_SWEEP | FLAG_AUTO_SUN;

static volatile bool pendingOtaToggle = false;
static volatile bool rxOtaEnable = false;

static volatile bool pendingCallPulse = false;
static volatile uint8_t rxPulseCount = 0;

static volatile bool pendingWelcomeCfg = false;
static volatile uint8_t rxWelEffect = 1, rxWelGroup = 0x03, rxWelSpeed = 75, rxWelDur = 30, rxWelAction = 0;

static volatile bool pendingAModeColor = false;
static volatile uint8_t rxAR = 0x96, rxAG = 0xFF, rxAB = 0x06, rxAAction = 0;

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

// --- Low-level MELK 9-byte packet writers ---
static void sendMelkRaw(const uint8_t pkt[9]) {
  if (!melkConnected || !ledChar) return;
  ledChar->writeValue((uint8_t *)pkt, 9, false);
}

static void sendMelkRgbPacket(uint8_t r, uint8_t g, uint8_t b) {
  uint8_t pkt[9] = {0x7E, 0x07, 0x05, 0x03, r, g, b, 0x10, 0xEF};
  sendMelkRaw(pkt);
  lastSentR = r;
  lastSentG = g;
  lastSentB = b;
  forceStaticSend = false;
}

static void sendMelkSpeedPacket(uint8_t speedPct) {
  uint8_t spd = (speedPct > 100U) ? 100U : speedPct;
  uint8_t pkt[9] = {0x7E, 0x04, 0x02, spd, 0xFF, 0xFF, 0xFF, 0x00, 0xEF};
  sendMelkRaw(pkt);
}

static void sendMelkEffectPacket(uint8_t effectId, uint8_t groupByte) {
  uint8_t pkt[9] = {0x7E, 0x05, 0x03, effectId, groupByte, 0xFF, 0xFF, 0x00, 0xEF};
  sendMelkRaw(pkt);
}

static void triggerHardwareWelcomeAnimation() {
  if (!melkConnected) return;
  callStepsRemaining = 0;
  previewAModeUntilMs = 0;
  welcomePhase = WELCOME_SEND_SPEED;
  welcomeStepMs = millis();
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
  void onDisconnect(BLEClient *) override {
    melkConnected = false;
    welcomePhase = WELCOME_IDLE;
  }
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

      case 0x04:  // [0x04, pulseCount (0..5)]
        rxPulseCount = (data[1] > 5) ? 5 : data[1];
        pendingCallPulse = true;
        break;

      case 0x05:  // [0x05, effectId, groupByte, speedPct, durTenths, action(0=preview,1=save+preview,2=save)]
        if (len >= 6) {
          rxWelEffect = data[1];
          rxWelGroup  = data[2];
          rxWelSpeed  = (data[3] < 1) ? 1 : ((data[3] > 100) ? 100 : data[3]);
          rxWelDur    = (data[4] < 10) ? 10 : ((data[4] > 100) ? 100 : data[4]);
          rxWelAction = data[5];
          pendingWelcomeCfg = true;
        }
        break;

      case 0x06:  // [0x06, r, g, b, action(0=preview, 1=save)]
        if (len >= 5) {
          rxAR      = data[1];
          rxAG      = data[2];
          rxAB      = data[3];
          rxAAction = data[4];
          pendingAModeColor = true;
        }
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
    return (curMin >= startMin) || (curMin < endMin);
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

  // 17 bytes fits inside standard 20-byte BLE ATT payload without MTU negotiation
  uint8_t pkt[17] = {
    (uint8_t)(timeSynced ? 1 : 0),
    h,
    m,
    (uint8_t)((cfgNightStartMin >> 8) & 0xFF),
    (uint8_t)(cfgNightStartMin & 0xFF),
    (uint8_t)((cfgNightEndMin >> 8) & 0xFF),
    (uint8_t)(cfgNightEndMin & 0xFF),
    cfgReductionPct,
    statusFlags,
    getEffectiveBrightnessPct(),
    cfgWelcomeEffectId,
    cfgWelcomeGroup,
    cfgWelcomeSpeed,
    cfgWelcomeDurTenths,
    COLORS[2].r,
    COLORS[2].g,
    COLORS[2].b
  };
  statusChar->setValue(pkt, sizeof(pkt));
  if (notifyPhone && phoneConnected) {
    statusChar->notify();
  }
}

// --- OTA Wi-Fi Management ---
static void startOtaWiFi() {
  if (otaActive) return;

  if (WIFI_STA_SSID[0] != '\0') {
    WiFi.mode(WIFI_AP_STA);
    WiFi.begin(WIFI_STA_SSID, WIFI_STA_PASS);
  } else {
    WiFi.mode(WIFI_AP);
  }
  WiFi.softAP(OTA_AP_SSID, OTA_AP_PASS);

  if (!otaInitialized) {
    ArduinoOTA.setHostname(OTA_HOSTNAME);
    if (OTA_PASSWORD[0] != '\0') {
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
    ArduinoOTA.begin();
    otaInitialized = true;
  }

  otaActive = true;
  otaActivatedMs = millis();
  Serial.print("OTA AP active, IP: ");
  Serial.println(WiFi.softAPIP());
}

static void stopOtaWiFi() {
  if (!otaActive) return;
  WiFi.softAPdisconnect(true);
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  otaActive = false;
  otaInProgress = false;
}

// --- MELK Connection ---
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
  forceStaticSend = true;
  welcomePhase = WELCOME_IDLE;
  callStepsRemaining = 0;

  if (!welcomeDoneThisBoot) {
    welcomeDoneThisBoot = true;
    if (cfgFlags & FLAG_WELCOME_SWEEP) {
      triggerHardwareWelcomeAnimation();
    }
  }

  updateStatusCharacteristic(true);
  return true;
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

// --- Clean Non-Glitchy Lighting Controller ---
static void updateLightingController(uint32_t nowMs) {
  if (!melkConnected) return;

  // 1. Hardware Addressable Welcome Sequencer
  if (welcomePhase != WELCOME_IDLE) {
    if (welcomePhase == WELCOME_SEND_SPEED) {
      sendMelkSpeedPacket(cfgWelcomeSpeed);
      welcomePhase = WELCOME_SEND_EFFECT;
      welcomeStepMs = nowMs;
      return;
    }
    if (welcomePhase == WELCOME_SEND_EFFECT) {
      if (nowMs - welcomeStepMs >= MELK_CMD_GAP_MS) {
        sendMelkEffectPacket(cfgWelcomeEffectId, cfgWelcomeGroup);
        welcomePhase = WELCOME_RUNNING_HW;
        welcomeStepMs = nowMs;
      }
      return;
    }
    if (welcomePhase == WELCOME_RUNNING_HW) {
      uint32_t durMs = (uint32_t)cfgWelcomeDurTenths * 100UL;
      if (nowMs - welcomeStepMs >= durMs) {
        welcomePhase = WELCOME_IDLE;
        forceStaticSend = true;  // exit hardware effect into active static DNA color
      } else {
        return;  // keep BLE quiet while MELK runs its internal addressable animation
      }
    }
  }

  // 2. Slow, Slave-Safe Incoming Call Double Pulse (1 packet every 480 ms)
  if (callStepsRemaining > 0) {
    if (nowMs - lastCallStepMs >= CALL_PULSE_STEP_MS) {
      lastCallStepMs = nowMs;
      const ColorRange &c = getActiveBaseColor();
      bool isLowStep = ((callStepsRemaining % 2U) == 0U);
      uint8_t pct = isLowStep ? CALL_PULSE_LOW_PCT : 100U;
      sendMelkRgbPacket(scaleChannel(c.r, pct), scaleChannel(c.g, pct), scaleChannel(c.b, pct));
      callStepsRemaining--;
      if (callStepsRemaining == 0) {
        forceStaticSend = true;
      }
    }
    return;
  }
  if (forceStaticSend && lastCallStepMs != 0 && (nowMs - lastCallStepMs < CALL_PULSE_STEP_MS)) {
    return;  // let the final call pulse hold for 480 ms before settling
  }
  lastCallStepMs = 0;

  // 3. Temporary A-Mode Live Preview (allows tuning Green while parked in N or D)
  const ColorRange *targetColor = &getActiveBaseColor();
  if (previewAModeUntilMs != 0) {
    if ((int32_t)(previewAModeUntilMs - nowMs) > 0) {
      targetColor = &COLORS[2];
    } else {
      previewAModeUntilMs = 0;
      forceStaticSend = true;
    }
  }

  // 4. Instant, Single-Packet Static RGB Output (zero packet spam, zero slave desync)
  uint8_t pct = getEffectiveBrightnessPct();
  uint8_t wantR = scaleChannel(targetColor->r, pct);
  uint8_t wantG = scaleChannel(targetColor->g, pct);
  uint8_t wantB = scaleChannel(targetColor->b, pct);

  if (forceStaticSend || wantR != lastSentR || wantG != lastSentG || wantB != lastSentB) {
    sendMelkRgbPacket(wantR, wantG, wantB);
  }
}

static void persistLastColorIfNeeded(uint32_t nowMs) {
  if (nowMs - lastNvsSaveCheckMs < 5000) return;
  lastNvsSaveCheckMs = nowMs;

  uint8_t col = (uint8_t)((lastValidColorIdx >= 0 && lastValidColorIdx < NUM_COLORS)
                            ? lastValidColorIdx : 1);
  if (col != savedNvsColorIdx) {
    savedNvsColorIdx = col;
    prefs.putUChar("lastCol", savedNvsColorIdx);
  }
}

static void processPhoneCommands() {
  bool notify = false;

  if (pendingTimeSync) {
    pendingTimeSync = false;
    setInternalClock(rxHour, rxMin, rxSec);
    scheduledBrightness = computeScheduledBrightness();
    notify = true;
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
    scheduledBrightness = computeScheduledBrightness();
    notify = true;
  }

  if (pendingOtaToggle) {
    pendingOtaToggle = false;
    if (rxOtaEnable) startOtaWiFi();
    else stopOtaWiFi();
    notify = true;
  }

  if (pendingCallPulse) {
    pendingCallPulse = false;
    uint8_t pulses = rxPulseCount;
    if (pulses > 0 && melkConnected && welcomePhase == WELCOME_IDLE) {
      callStepsRemaining = (uint8_t)(pulses * 2U);
      lastCallStepMs = millis() - CALL_PULSE_STEP_MS;
    } else if (pulses == 0) {
      callStepsRemaining = 0;
      forceStaticSend = true;
    }
  }

  if (pendingWelcomeCfg) {
    pendingWelcomeCfg = false;
    cfgWelcomeEffectId  = rxWelEffect;
    cfgWelcomeGroup     = rxWelGroup;
    cfgWelcomeSpeed     = rxWelSpeed;
    cfgWelcomeDurTenths = rxWelDur;
    uint8_t act = rxWelAction;

    if (act == 1 || act == 2) {
      prefs.putUChar("wEff", cfgWelcomeEffectId);
      prefs.putUChar("wGrp", cfgWelcomeGroup);
      prefs.putUChar("wSpd", cfgWelcomeSpeed);
      prefs.putUChar("wDur", cfgWelcomeDurTenths);
      notify = true;
    }
    if (act == 0 || act == 1) {
      triggerHardwareWelcomeAnimation();
    }
  }

  if (pendingAModeColor) {
    pendingAModeColor = false;
    COLORS[2].r = rxAR;
    COLORS[2].g = rxAG;
    COLORS[2].b = rxAB;
    uint8_t act = rxAAction;

    if (act == 1) {
      prefs.putUChar("aModeR", COLORS[2].r);
      prefs.putUChar("aModeG", COLORS[2].g);
      prefs.putUChar("aModeB", COLORS[2].b);
      notify = true;
    }
    if (activeColorIdx != 2) {
      previewAModeUntilMs = millis() + COLOR_PREVIEW_MS;
    }
    welcomePhase = WELCOME_IDLE;
    forceStaticSend = true;
  }

  if (notify) {
    updateStatusCharacteristic(true);
  }
}

void setup() {
  Serial.begin(115200);
  WiFi.mode(WIFI_OFF);

  analogSetPinAttenuation(ADC_PIN, ADC_11db);

  prefs.begin("autoled", false);
  cfgNightStartMin    = prefs.getUShort("nStartM", 20 * 60);
  cfgNightEndMin      = prefs.getUShort("nEndM",   6 * 60);
  cfgReductionPct     = prefs.getUChar("nRed",     30);
  cfgFlags            = prefs.getUChar("flags",    FLAG_WELCOME_SWEEP | FLAG_AUTO_SUN);
  savedNvsColorIdx    = prefs.getUChar("lastCol",  1);
  cfgWelcomeEffectId  = prefs.getUChar("wEff",     0x01);
  cfgWelcomeGroup     = prefs.getUChar("wGrp",     0x03);
  cfgWelcomeSpeed     = prefs.getUChar("wSpd",     75);
  cfgWelcomeDurTenths = prefs.getUChar("wDur",     30);
  COLORS[2].r         = prefs.getUChar("aModeR",   0x96);
  COLORS[2].g         = prefs.getUChar("aModeG",   0xFF);
  COLORS[2].b         = prefs.getUChar("aModeB",   0x06);

  if (savedNvsColorIdx >= NUM_COLORS) savedNvsColorIdx = 1;
  lastValidColorIdx = savedNvsColorIdx;

  // Quick 60 ms boot ADC sample so active DNA mode is ready before MELK connects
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

  updateLightingController(nowMs);
  persistLastColorIfNeeded(nowMs);

  delay(1);
}
