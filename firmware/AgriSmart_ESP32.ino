/*
  AgriSmart ESP32 firmware
  3 soil-moisture zones + 3 active-LOW relay outputs.
  ESP32 communicates with the Node.js backend over the local network.
*/

#include <WiFi.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>

// ---------- WIFI: ENTER YOUR NETWORK DETAILS ----------
const char* WIFI_SSID = "YOUR_WIFI_NAME";
const char* WIFI_PASSWORD = "YOUR_WIFI_PASSWORD";

// ---------- NODE.JS COMPUTER LAN ADDRESS ----------
// Example: http://192.168.1.100:3000
const char* BACKEND_URL = "http://192.168.1.100:3000";

// ---------- HARDWARE PINS (PRESERVED) ----------
const int ZONES = 3;
const int sensorPins[ZONES] = {35, 34, 39};
const int relayPins[ZONES]  = {25, 27, 25};

// Relay modules are assumed ACTIVE-LOW.
const int RELAY_ON  = LOW;
const int RELAY_OFF = HIGH;

// ---------- MOISTURE SETTINGS ----------
const float thresholds[ZONES] = {45.0, 55.0, 60.0};

// Calibration supplied for this project:
// raw 4095 = dry (0%); raw 1500 = wet (100%).
const int RAW_DRY = 4095;
const int RAW_WET = 1500;

// Analog-only open-wire detection is inherently imperfect.
// A reading near zero is treated as disconnected.
// A floating/unplugged wire can still produce a plausible ADC value.
const int DISCONNECTED_RAW_MAX = 5;

// ---------- AUTOMATIC SCHEDULE ----------
const unsigned long WATER_DURATION_MS = 2UL * 60UL * 1000UL; // 2 minutes per eligible zone
const unsigned long CYCLE_INTERVAL_MS = 24UL * 60UL * 60UL * 1000UL; // 23h58 off + 2m zone run target
const unsigned long SENSOR_INTERVAL_MS = 2000UL;
const unsigned long BACKEND_INTERVAL_MS = 1000UL;
const unsigned long WEATHER_RETRY_MS = 10UL * 60UL * 1000UL;

struct ZoneData {
  int raw = 0;
  float percentage = 0;
  bool connected = false;
  bool relayOn = false;
};

ZoneData zones[ZONES];

enum RunState { IDLE, WATERING };
RunState runState = IDLE;

String operatingMode = "auto"; // "auto" or "manual"
bool manualPumpOn = false;
bool weatherAvailable = false;
bool rainDetected = true; // fail-safe until backend provides weather

int activeZone = -1;
unsigned long wateringStartedAt = 0;
unsigned long nextCycleAt = 0;
unsigned long lastSensorRead = 0;
unsigned long lastBackendPost = 0;
unsigned long lastCommandPoll = 0;
unsigned long nextWeatherRetryAt = 0;
unsigned long cycleStartedAt = 0;

bool backendAvailable = false;

float rawToPercentage(int raw) {
  float value = (float)(RAW_DRY - raw) * 100.0f / (float)(RAW_DRY - RAW_WET);
  return constrain(value, 0.0f, 100.0f);
}

void setZoneRelay(int zone, bool on) {
  if (zone < 0 || zone >= ZONES) return;
  digitalWrite(relayPins[zone], on ? RELAY_ON : RELAY_OFF);
  zones[zone].relayOn = on;
}

void allRelaysOff() {
  for (int i = 0; i < ZONES; i++) setZoneRelay(i, false);
  manualPumpOn = false;
  activeZone = -1;
  runState = IDLE;
}

void readAllSensors() {
  for (int i = 0; i < ZONES; i++) {
    uint32_t total = 0;
    const int samples = 12;
    for (int s = 0; s < samples; s++) {
      total += analogRead(sensorPins[i]);
      delay(2);
    }

    int raw = total / samples;
    zones[i].raw = raw;
    zones[i].connected = raw > DISCONNECTED_RAW_MAX;
    zones[i].percentage = zones[i].connected ? rawToPercentage(raw) : 0.0f;

    // Never keep watering a zone whose sensor is now reporting disconnected.
    if (!zones[i].connected && zones[i].relayOn) {
      // Turn off only the affected output. The automatic state machine
      // will skip this zone and continue with the next one.
      setZoneRelay(i, false);
    }
  }
}

void startNextEligibleZone() {
  for (int i = activeZone + 1; i < ZONES; i++) {
    if (!zones[i].connected) {
      Serial.printf("Zone %d skipped: NO CONNECTION\n", i + 1);
      continue;
    }
    if (zones[i].percentage >= thresholds[i]) {
      Serial.printf("Zone %d skipped: moisture %.1f%% meets threshold %.1f%%\n",
                    i + 1, zones[i].percentage, thresholds[i]);
      continue;
    }

    activeZone = i;
    setZoneRelay(i, true);
    wateringStartedAt = millis();
    runState = WATERING;
    Serial.printf("Watering Zone %d for 2 minutes (moisture %.1f%%)\n",
                  i + 1, zones[i].percentage);
    return;
  }

  // All zones have been checked.
  allRelaysOff();
  nextCycleAt = cycleStartedAt + CYCLE_INTERVAL_MS;
  Serial.println("Automatic cycle complete. Next cycle in approximately 24 hours.");
}

void beginAutomaticCycle() {
  readAllSensors();
  cycleStartedAt = millis();
  activeZone = -1;
  Serial.println("Starting automatic zone check...");
  startNextEligibleZone();
}

void updateAutomaticSystem() {
  if (operatingMode != "auto") return;

  if (runState == WATERING) {
    // A disconnected sensor must immediately stop its own zone.
    if (activeZone < 0 || !zones[activeZone].connected) {
      if (activeZone >= 0) setZoneRelay(activeZone, false);
      activeZone = -1;
      runState = IDLE;
      startNextEligibleZone();
      return;
    }

    if (millis() - wateringStartedAt >= WATER_DURATION_MS) {
      setZoneRelay(activeZone, false);
      Serial.printf("Zone %d watering finished.\n", activeZone + 1);
      runState = IDLE;
      startNextEligibleZone();
    }
    return;
  }

  if (nextCycleAt == 0 || (long)(millis() - nextCycleAt) >= 0) {
    if (!weatherAvailable) {
      if (millis() >= nextWeatherRetryAt) {
        Serial.println("Automatic watering paused: weather data unavailable.");
        nextWeatherRetryAt = millis() + WEATHER_RETRY_MS;
      }
      return;
    }

    if (rainDetected) {
      if (millis() >= nextWeatherRetryAt) {
        Serial.println("Automatic watering paused: rain detected.");
        nextWeatherRetryAt = millis() + WEATHER_RETRY_MS;
      }
      return;
    }

    beginAutomaticCycle();
  }
}

void applyManualState(bool on) {
  operatingMode = "manual";
  manualPumpOn = on;

  if (on) {
    activeZone = -1;
    runState = IDLE;
    for (int i = 0; i < ZONES; i++) {
      // Manual override intentionally controls all three relay outputs.
      setZoneRelay(i, true);
    }
    Serial.println("MANUAL: all three zone relays ON.");
  } else {
    allRelaysOff();
    operatingMode = "manual";
    Serial.println("MANUAL: all three zone relays OFF.");
  }
}

void pollBackendCommands() {
  if (WiFi.status() != WL_CONNECTED) return;

  HTTPClient http;
  String url = String(BACKEND_URL) + "/commands";
  http.begin(url);
  http.setTimeout(3000);

  int code = http.GET();
  if (code == HTTP_CODE_OK) {
    backendAvailable = true;
    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, http.getString());

    if (!err) {
      const char* mode = doc["mode"] | "auto";
      operatingMode = String(mode);

      bool wa = doc["weatherAvailable"] | false;
      bool rain = doc["rainDetected"] | true;
      weatherAvailable = wa;
      rainDetected = rain;

      const char* manualCommand = doc["manualCommand"] | "";
      if (String(manualCommand) == "on") {
        applyManualState(true);
      } else if (String(manualCommand) == "off") {
        applyManualState(false);
      }

      if (operatingMode == "auto" && runState == IDLE && manualPumpOn) {
        allRelaysOff();
        operatingMode = "auto";
      }
    }
  } else {
    backendAvailable = false;
  }

  http.end();

  // Fail-safe: if backend disappears, stop outputs rather than leave irrigation running.
  if (!backendAvailable) {
    allRelaysOff();
  }
}

void postTelemetry() {
  if (WiFi.status() != WL_CONNECTED) return;

  JsonDocument doc;
  doc["ip"] = WiFi.localIP().toString();
  doc["uptime"] = millis() / 1000;
  doc["pumpState"] = false;
  doc["mode"] = operatingMode;
  doc["weatherAvailable"] = weatherAvailable;
  doc["rainDetected"] = rainDetected;

  JsonArray arr = doc["zones"].to<JsonArray>();
  bool anyRelayOn = false;

  for (int i = 0; i < ZONES; i++) {
    JsonObject z = arr.add<JsonObject>();
    z["zone"] = i + 1;
    z["connected"] = zones[i].connected;
    z["percentage"] = zones[i].percentage;
    z["raw"] = zones[i].raw;
    z["threshold"] = thresholds[i];
    z["relayOn"] = zones[i].relayOn;
    anyRelayOn = anyRelayOn || zones[i].relayOn;
  }
  doc["pumpState"] = anyRelayOn;

  String body;
  serializeJson(doc, body);

  HTTPClient http;
  http.begin(String(BACKEND_URL) + "/telemetry");
  http.addHeader("Content-Type", "application/json");
  http.setTimeout(3000);
  int code = http.POST(body);
  backendAvailable = (code >= 200 && code < 300);
  http.end();

  if (!backendAvailable) {
    Serial.println("Backend telemetry POST failed.");
    allRelaysOff();
  }
}

void connectWiFi() {
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.print("Connecting to Wi-Fi");

  unsigned long started = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - started < 20000) {
    delay(500);
    Serial.print(".");
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("\nWi-Fi connected.");
    Serial.print("ESP32 IP: ");
    Serial.println(WiFi.localIP());
  } else {
    Serial.println("\nWi-Fi connection failed. Relays remain OFF.");
    allRelaysOff();
  }
}

void setup() {
  Serial.begin(115200);

  for (int i = 0; i < ZONES; i++) {
    pinMode(relayPins[i], OUTPUT);
    digitalWrite(relayPins[i], RELAY_OFF);
    analogReadResolution(12);
    analogSetPinAttenuation(sensorPins[i], ADC_11db);
  }

  allRelaysOff();
  connectWiFi();

  // First automatic cycle becomes due immediately, but waits for valid weather.
  nextCycleAt = millis();
  nextWeatherRetryAt = 0;
}

void loop() {
  if (WiFi.status() != WL_CONNECTED) {
    allRelaysOff();
    WiFi.reconnect();
    delay(1000);
    return;
  }

  unsigned long now = millis();

  if (now - lastSensorRead >= SENSOR_INTERVAL_MS) {
    lastSensorRead = now;
    readAllSensors();
  }

  if (now - lastCommandPoll >= BACKEND_INTERVAL_MS) {
    lastCommandPoll = now;
    pollBackendCommands();
  }

  updateAutomaticSystem();

  if (now - lastBackendPost >= 3000UL) {
    lastBackendPost = now;
    postTelemetry();
  }

  delay(20);
}
