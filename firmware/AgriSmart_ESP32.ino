
/*
  AgriSmart ESP32 Firmware

  Hardware:
    Zone 1 sensor: GPIO 35
    Zone 2 sensor: GPIO 34
    Zone 3 sensor: GPIO 33

    Zone 1 relay: GPIO 25
    Zone 2 relay: GPIO 26
    Zone 3 relay: GPIO 27

  Sensors: Capacitive Soil Moisture Sensor V2
  Sensor supply: 3.3V
  Relay logic: ACTIVE-LOW (verify your relay module)

  Backend:
    Render HTTPS
*/

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <math.h>

// =====================================================
// WIFI
// =====================================================

const char* WIFI_SSID = "Converge_2.4GHz_zeUR6c";
const char* WIFI_PASSWORD = "NXxeHbAK";

// =====================================================
// RENDER BACKEND
// =====================================================

const char* BACKEND_URL =
  "https://this-f-plant-has-too-much-work-dashboard.onrender.com";

// Requires an Arduino-ESP32 core that supports
// WiFiClientSecure::useBuiltinCACertBundle().

// =====================================================
// HARDWARE
// =====================================================

const int ZONES = 3;

const int sensorPins[ZONES] = {
  35, 34, 33
};

const int relayPins[ZONES] = {
  25, 26, 27
};

// Assumes active-LOW relay modules.
// Change these only if your module uses active-HIGH logic.
const int RELAY_ON = LOW;
const int RELAY_OFF = HIGH;

// =====================================================
// MOISTURE CALIBRATION
// =====================================================

// Provisional values from the original firmware.
// These are starting values, NOT verified calibration.
// Replace each zone's values after measuring its own
// sensor in dry soil and wet soil.

const int RAW_DRY[ZONES] = {
  4095, 4095, 4095
};

const int RAW_WET[ZONES] = {
  1500, 1500, 1500
};

const float thresholds[ZONES] = {
  45.0, 55.0, 60.0
};

// Software plausibility checks.
// These do not guarantee open-wire detection.
const int SENSOR_RAW_MIN = 40;
const int SENSOR_RAW_MAX = 4050;
const int SENSOR_MAX_SPREAD = 350;

// =====================================================
// TIMING
// =====================================================

const unsigned long WATER_DURATION_MS =
  2UL * 60UL * 1000UL;

const unsigned long CYCLE_INTERVAL_MS =
  24UL * 60UL * 60UL * 1000UL;

const unsigned long SENSOR_INTERVAL_MS = 2000UL;
const unsigned long COMMAND_INTERVAL_MS = 2000UL;
const unsigned long TELEMETRY_INTERVAL_MS = 5000UL;
const unsigned long WEATHER_RETRY_MS = 10UL * 60UL * 1000UL;

// =====================================================
// DATA STRUCTURES
// =====================================================

struct ZoneData {
  int raw = 0;
  int spread = 0;
  float percentage = 0.0f;
  bool connected = false;
  bool relayOn = false;
};

ZoneData zones[ZONES];

enum RunState {
  IDLE,
  WATERING
};

RunState runState = IDLE;

String operatingMode = "auto";

bool manualPumpOn = false;
bool weatherAvailable = false;
bool rainDetected = true;
bool backendAvailable = false;

int activeZone = -1;
int nextZoneIndex = 0;

unsigned long wateringStartedAt = 0;
unsigned long cycleStartedAt = 0;
unsigned long nextCycleAt = 0;

unsigned long lastSensorRead = 0;
unsigned long lastCommandPoll = 0;
unsigned long lastTelemetryPost = 0;
unsigned long nextWeatherRetryAt = 0;

// =====================================================
// MOISTURE CONVERSION
// =====================================================

float rawToPercentage(int zone, int raw) {
  int dry = RAW_DRY[zone];
  int wet = RAW_WET[zone];

  if (dry == wet) {
    return 0.0f;
  }

  float value =
    ((float)(dry - raw) * 100.0f) /
    (float)(dry - wet);

  return constrain(value, 0.0f, 100.0f);
}

// =====================================================
// RELAY CONTROL
// =====================================================

void setZoneRelay(int zone, bool on) {
  if (zone < 0 || zone >= ZONES) {
    return;
  }

  // Never activate a zone with an invalid sensor reading.
  if (on && !zones[zone].connected) {
    on = false;
  }

  digitalWrite(
    relayPins[zone],
    on ? RELAY_ON : RELAY_OFF
  );

  zones[zone].relayOn = on;
}

void allRelaysOff() {
  for (int i = 0; i < ZONES; i++) {
    digitalWrite(relayPins[i], RELAY_OFF);
    zones[i].relayOn = false;
  }

  manualPumpOn = false;
  activeZone = -1;
  nextZoneIndex = 0;
  runState = IDLE;
}

// =====================================================
// SENSOR READING
// =====================================================

void readAllSensors() {
  for (int i = 0; i < ZONES; i++) {
    const int samples = 12;

    uint32_t total = 0;
    int minimum = 4095;
    int maximum = 0;

    for (int s = 0; s < samples; s++) {
      int reading = analogRead(sensorPins[i]);

      total += reading;

      if (reading < minimum) {
        minimum = reading;
      }

      if (reading > maximum) {
        maximum = reading;
      }

      delay(2);
    }

    int raw = total / samples;
    int spread = maximum - minimum;

    zones[i].raw = raw;
    zones[i].spread = spread;

    bool plausible =
      raw >= SENSOR_RAW_MIN &&
      raw <= SENSOR_RAW_MAX &&
      spread <= SENSOR_MAX_SPREAD;

    zones[i].connected = plausible;

    if (plausible) {
      zones[i].percentage =
        rawToPercentage(i, raw);
    } else {
      zones[i].percentage = 0.0f;

      // Immediately stop only the affected zone.
      if (zones[i].relayOn) {
        setZoneRelay(i, false);
      }
    }

    Serial.printf(
      "Zone %d | Raw: %d | Spread: %d | Moisture: %.1f%% | Sensor: %s\n",
      i + 1,
      raw,
      spread,
      zones[i].percentage,
      zones[i].connected ? "VALID READING" : "INVALID READING"
    );
  }
}

// =====================================================
// MANUAL MODE
// =====================================================

void applyManualOutputs() {
  if (!manualPumpOn) {
    for (int i = 0; i < ZONES; i++) {
      setZoneRelay(i, false);
    }
    return;
  }

  bool anyEligibleZone = false;

  for (int i = 0; i < ZONES; i++) {
    if (zones[i].connected) {
      setZoneRelay(i, true);
      anyEligibleZone = true;
    } else {
      setZoneRelay(i, false);
    }
  }

  if (!anyEligibleZone) {
    Serial.println(
      "MANUAL: No valid sensor readings. All relays OFF."
    );
  }
}

void applyManualState(bool on) {
  operatingMode = "manual";

  activeZone = -1;
  runState = IDLE;

  manualPumpOn = on;

  if (on) {
    applyManualOutputs();
    Serial.println(
      "MANUAL: Eligible sensor zones activated."
    );
  } else {
    for (int i = 0; i < ZONES; i++) {
      setZoneRelay(i, false);
    }

    Serial.println("MANUAL: All relays OFF.");
  }
}

// =====================================================
// AUTOMATIC WATERING
// =====================================================

void startNextEligibleZone() {
  while (nextZoneIndex < ZONES) {
    int i = nextZoneIndex;
    nextZoneIndex++;

    if (!zones[i].connected) {
      Serial.printf(
        "Zone %d skipped: invalid sensor reading.\n",
        i + 1
      );
      continue;
    }

    if (zones[i].percentage >= thresholds[i]) {
      Serial.printf(
        "Zone %d skipped: moisture %.1f%% meets threshold %.1f%%.\n",
        i + 1,
        zones[i].percentage,
        thresholds[i]
      );
      continue;
    }

    activeZone = i;

    setZoneRelay(i, true);

    if (!zones[i].relayOn) {
      activeZone = -1;
      continue;
    }

    wateringStartedAt = millis();
    runState = WATERING;

    Serial.printf(
      "Watering Zone %d for 2 minutes. Moisture: %.1f%%\n",
      i + 1,
      zones[i].percentage
    );

    return;
  }

  allRelaysOff();

  // The next cycle is scheduled from the start of this cycle.
  nextCycleAt = cycleStartedAt + CYCLE_INTERVAL_MS;

  Serial.println(
    "Automatic cycle complete. Waiting for next cycle."
  );
}

void beginAutomaticCycle() {
  readAllSensors();

  cycleStartedAt = millis();
  nextZoneIndex = 0;
  activeZone = -1;
  runState = IDLE;

  Serial.println("Starting automatic zone check.");

  startNextEligibleZone();
}

void updateAutomaticSystem() {
  if (operatingMode != "auto") {
    return;
  }

  if (runState == WATERING) {
    if (
      activeZone < 0 ||
      !zones[activeZone].connected
    ) {
      if (activeZone >= 0) {
        setZoneRelay(activeZone, false);

        Serial.printf(
          "Zone %d stopped: invalid sensor reading.\n",
          activeZone + 1
        );
      }

      activeZone = -1;
      runState = IDLE;

      startNextEligibleZone();
      return;
    }

    if (
      millis() - wateringStartedAt >=
      WATER_DURATION_MS
    ) {
      setZoneRelay(activeZone, false);

      Serial.printf(
        "Zone %d watering finished.\n",
        activeZone + 1
      );

      activeZone = -1;
      runState = IDLE;

      startNextEligibleZone();
    }

    return;
  }

  if (
    nextCycleAt == 0 ||
    (long)(millis() - nextCycleAt) >= 0
  ) {
    if (!weatherAvailable) {
      if (millis() >= nextWeatherRetryAt) {
        Serial.println(
          "Automatic watering paused: weather unavailable."
        );

        nextWeatherRetryAt =
          millis() + WEATHER_RETRY_MS;
      }

      return;
    }

    if (rainDetected) {
      if (millis() >= nextWeatherRetryAt) {
        Serial.println(
          "Automatic watering paused: rain detected."
        );

        nextWeatherRetryAt =
          millis() + WEATHER_RETRY_MS;
      }

      return;
    }

    beginAutomaticCycle();
  }
}

// =====================================================
// HTTPS REQUEST HELPERS
// =====================================================

bool performGET(
  const String& path,
  String& responseBody
) {
  WiFiClientSecure client;

  // Use the ESP32 certificate bundle for TLS verification.
  client.useBuiltinCACertBundle();

  HTTPClient http;

  String url = String(BACKEND_URL) + path;

  if (!http.begin(client, url)) {
    return false;
  }

  http.setTimeout(10000);

  int code = http.GET();

  if (code == HTTP_CODE_OK) {
    responseBody = http.getString();
    http.end();
    return true;
  }

  Serial.printf("GET failed: HTTP %d\n", code);

  http.end();
  return false;
}

bool performPOST(
  const String& path,
  const String& body
) {
  WiFiClientSecure client;

  client.useBuiltinCACertBundle();

  HTTPClient http;

  String url = String(BACKEND_URL) + path;

  if (!http.begin(client, url)) {
    return false;
  }

  http.addHeader(
    "Content-Type",
    "application/json"
  );

  http.setTimeout(10000);

  int code = http.POST(body);

  bool success =
    code >= 200 && code < 300;

  if (!success) {
    Serial.printf("POST failed: HTTP %d\n", code);
  }

  http.end();

  return success;
}

// =====================================================
// BACKEND COMMAND POLLING
// =====================================================

void pollBackendCommands() {
  String response;

  if (!performGET("/commands", response)) {
    backendAvailable = false;

    Serial.println(
      "Backend command request failed. Relays OFF."
    );

    allRelaysOff();
    return;
  }

  JsonDocument doc;

  DeserializationError error =
    deserializeJson(doc, response);

  if (error) {
    backendAvailable = false;
    allRelaysOff();

    Serial.println("Invalid backend command JSON.");
    return;
  }

  backendAvailable = true;

  const char* mode =
    doc["mode"] | "auto";

  String newMode = String(mode);

  bool weather =
    doc["weatherAvailable"] | false;

  bool rain =
    doc["rainDetected"] | true;

  weatherAvailable = weather;
  rainDetected = rain;

  // Handle mode changes.
  if (newMode != operatingMode) {
    allRelaysOff();

    operatingMode = newMode;

    if (operatingMode == "auto") {
      nextCycleAt = millis();
      nextWeatherRetryAt = 0;

      Serial.println("Operating mode: AUTO");
    } else {
      Serial.println("Operating mode: MANUAL");
    }
  }

  const char* command =
    doc["manualCommand"] | "";

  String manualCommand = String(command);

  if (manualCommand == "on") {
    applyManualState(true);
  }

  if (manualCommand == "off") {
    manualPumpOn = false;

    for (int i = 0; i < ZONES; i++) {
      setZoneRelay(i, false);
    }

    activeZone = -1;
    runState = IDLE;

    Serial.println("Manual OFF command received.");
  }
}

// =====================================================
// TELEMETRY
// =====================================================

void postTelemetry() {
  JsonDocument doc;

  doc["ip"] = WiFi.localIP().toString();
  doc["uptime"] = millis() / 1000;
  doc["mode"] = operatingMode;

  doc["weatherAvailable"] = weatherAvailable;
  doc["rainDetected"] = rainDetected;

  JsonArray arr =
    doc["zones"].to<JsonArray>();

  bool anyRelayOn = false;

  for (int i = 0; i < ZONES; i++) {
    JsonObject zone =
      arr.add<JsonObject>();

    zone["zone"] = i + 1;
    zone["connected"] = zones[i].connected;

    if (zones[i].connected) {
      zone["percentage"] =
        zones[i].percentage;
    } else {
      zone["percentage"] = nullptr;
    }

    zone["raw"] = zones[i].raw;
    zone["threshold"] = thresholds[i];
    zone["relayOn"] = zones[i].relayOn;

    anyRelayOn =
      anyRelayOn || zones[i].relayOn;
  }

  doc["pumpState"] = anyRelayOn;

  String body;
  serializeJson(doc, body);

  if (!performPOST("/telemetry", body)) {
    backendAvailable = false;

    Serial.println(
      "Telemetry failed. Stopping all relays."
    );

    allRelaysOff();
    return;
  }

  backendAvailable = true;

  Serial.println("Telemetry successfully sent.");
}

// =====================================================
// WIFI
// =====================================================

void connectWiFi() {
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  Serial.print("Connecting to Wi-Fi");

  unsigned long started = millis();

  while (
    WiFi.status() != WL_CONNECTED &&
    millis() - started < 20000
  ) {
    delay(500);
    Serial.print(".");
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("\nWi-Fi connected.");

    Serial.print("ESP32 IP: ");
    Serial.println(WiFi.localIP());
  } else {
    Serial.println(
      "\nWi-Fi connection failed. Relays OFF."
    );

    allRelaysOff();
  }
}

// =====================================================
// SETUP
// =====================================================

void setup() {
  Serial.begin(115200);

  // Initialize all relay outputs OFF first.
  for (int i = 0; i < ZONES; i++) {
    digitalWrite(relayPins[i], RELAY_OFF);
    pinMode(relayPins[i], OUTPUT);

    pinMode(sensorPins[i], INPUT);
    analogSetPinAttenuation(
      sensorPins[i],
      ADC_11db
    );
  }

  analogReadResolution(12);

  allRelaysOff();

  connectWiFi();

  nextCycleAt = millis();
  nextWeatherRetryAt = 0;

  Serial.println();
  Serial.println("AgriSmart ESP32 initialized.");
  Serial.println("Sensor pins: 35, 34, 33");
  Serial.println("Relay pins: 25, 26, 27");
  Serial.println("Backend: Render HTTPS");
}

// =====================================================
// MAIN LOOP
// =====================================================

void loop() {
  if (WiFi.status() != WL_CONNECTED) {
    allRelaysOff();

    WiFi.reconnect();

    delay(1000);
    return;
  }

  unsigned long now = millis();

  // Read sensors.
  if (
    now - lastSensorRead >=
    SENSOR_INTERVAL_MS
  ) {
    lastSensorRead = now;

    readAllSensors();

    // Keep manual mode limited to valid sensor zones.
    if (
      operatingMode == "manual" &&
      manualPumpOn
    ) {
      applyManualOutputs();
    }
  }

  // Poll Render commands.
  if (
    now - lastCommandPoll >=
    COMMAND_INTERVAL_MS
  ) {
    lastCommandPoll = now;

    pollBackendCommands();
  }

  // Automatic watering.
  if (backendAvailable) {
    updateAutomaticSystem();
  }

  // Send telemetry.
  if (
    now - lastTelemetryPost >=
    TELEMETRY_INTERVAL_MS
  ) {
    lastTelemetryPost = now;

    postTelemetry();
  }

  delay(20);
}
