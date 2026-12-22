
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>

// ==========================================
// WIFI CONFIGURATION
// ==========================================

const char* WIFI_SSID = "Converge_2.4GHz_zeUR6c";
const char* WIFI_PASSWORD = "NXxeHbAK";

// ==========================================
// BACKEND CONFIGURATION
// ==========================================

const char* BACKEND_URL =
  "https://this-f-plant-has-too-much-work-dashboard.onrender.com";

// ==========================================
// HARDWARE PINS
// ==========================================

// Soil moisture sensors
const int SENSOR_PINS[3] = {
  35, 34, 33
};

// Single shared pump relay
const int RELAY_PIN = 25;

// Change this only after verifying your relay module's
// trigger behavior.
const bool RELAY_ACTIVE_LOW = true;

// ==========================================
// SENSOR CONFIGURATION
// ==========================================

// Based on your provided raw calibration readings.
// Dry = lower moisture percentage.
// Wet = higher moisture percentage.

const int DRY_VALUE[3] = {
  3245, 3170, 1137
};

const int WET_VALUE[3] = {
  822, 702, 0
};

// Moisture thresholds for automatic watering.
const int MOISTURE_THRESHOLD[3] = {
  45, 55, 60
};

// Set a sensor to false when it is physically disconnected.
// Example: only Zone 1 connected:
// {true, false, false}
const bool SENSOR_ENABLED[3] = {
  true, true, true
};

// ==========================================
// TIMING
// ==========================================

const unsigned long SENSOR_INTERVAL = 3000;
const unsigned long COMMAND_INTERVAL = 3000;
const unsigned long TELEMETRY_INTERVAL = 5000;

// Automatic watering: 2 minutes
const unsigned long WATER_DURATION = 2UL * 60UL * 1000UL;

// Cooldown: 23 hours and 58 minutes
const unsigned long COOLDOWN_DURATION =
  23UL * 60UL * 60UL * 1000UL +
  58UL * 60UL * 1000UL;

// ==========================================
// SYSTEM VARIABLES
// ==========================================

struct ZoneData {
  int raw = 0;
  int moisture = 0;
  bool connected = false;
};

ZoneData zones[3];

bool pumpState = false;
bool autoMode = false;

bool automaticWateringActive = false;

unsigned long wateringStartedAt = 0;
unsigned long cooldownStartedAt = 0;

bool cooldownActive = false;

unsigned long lastSensorRead = 0;
unsigned long lastCommandCheck = 0;
unsigned long lastTelemetry = 0;

String lastCommandId = "";
String lastProcessedCommandId = "";

String timerState = "IDLE";
unsigned long timerRemainingMs = 0;

bool weatherAvailable = false;
bool isRaining = true;
String weatherDescription = "Weather unavailable";

String espIp = "";

// ==========================================
// RELAY CONTROL
// ==========================================

void setPump(bool on) {
  pumpState = on;

  int output;

  if (RELAY_ACTIVE_LOW) {
    output = on ? LOW : HIGH;
  } else {
    output = on ? HIGH : LOW;
  }

  digitalWrite(RELAY_PIN, output);

  Serial.print("Pump: ");
  Serial.println(on ? "ON" : "OFF");
}

// ==========================================
// WIFI CONNECTION
// ==========================================

void connectWiFi() {
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  Serial.print("Connecting to WiFi");

  unsigned long started = millis();

  while (WiFi.status() != WL_CONNECTED &&
         millis() - started < 20000) {
    delay(500);
    Serial.print(".");
  }

  Serial.println();

  if (WiFi.status() == WL_CONNECTED) {
    espIp = WiFi.localIP().toString();

    Serial.println("WiFi connected.");
    Serial.print("IP Address: ");
    Serial.println(espIp);
  } else {
    Serial.println("WiFi connection failed.");
  }
}

// ==========================================
// HTTPS REQUEST HELPER
// ==========================================

bool backendRequest(
  const String& path,
  const String& method,
  const String& body,
  String& response
) {
  if (WiFi.status() != WL_CONNECTED) {
    return false;
  }

  WiFiClientSecure client;

  // Temporary testing configuration.
  // For production, configure certificate validation.
  client.setInsecure();

  HTTPClient http;

  String url = String(BACKEND_URL) + path;

  if (!http.begin(client, url)) {
    Serial.println("HTTP begin failed.");
    return false;
  }

  http.setTimeout(8000);
  http.addHeader("Accept", "application/json");

  int httpCode = -1;

  if (method == "GET") {
    httpCode = http.GET();
  } else if (method == "POST") {
    http.addHeader("Content-Type", "application/json");
    httpCode = http.POST(body);
  }

  if (httpCode > 0) {
    response = http.getString();
  } else {
    Serial.print("HTTP error: ");
    Serial.println(http.errorToString(httpCode));
  }

  http.end();

  return httpCode >= 200 && httpCode < 300;
}

// ==========================================
// READ SOIL SENSORS
// ==========================================

int calculateMoisture(int raw, int dryValue, int wetValue) {
  if (dryValue == wetValue) {
    return 0;
  }

  float percentage =
    ((float)(dryValue - raw) /
     (float)(dryValue - wetValue)) * 100.0;

  percentage = constrain(percentage, 0, 100);

  return (int)round(percentage);
}

void readSensors() {
  for (int i = 0; i < 3; i++) {

    if (!SENSOR_ENABLED[i]) {
      zones[i].connected = false;
      zones[i].raw = 0;
      zones[i].moisture = 0;
      continue;
    }

    int reading = analogRead(SENSOR_PINS[i]);

    zones[i].raw = reading;

    // This is only a basic plausibility check.
    // A floating disconnected input can still produce
    // plausible readings.
    zones[i].connected =
      reading >= 0 && reading <= 4095;

    if (zones[i].connected) {
      zones[i].moisture = calculateMoisture(
        reading,
        DRY_VALUE[i],
        WET_VALUE[i]
      );
    }

    Serial.print("Zone ");
    Serial.print(i + 1);
    Serial.print(" | Raw: ");
    Serial.print(zones[i].raw);
    Serial.print(" | Moisture: ");
    Serial.print(zones[i].moisture);
    Serial.print("% | Sensor: ");
    Serial.println(
      zones[i].connected ? "ENABLED" : "DISABLED"
    );
  }
}

// ==========================================
// WEATHER STATUS
// ==========================================

void updateWeatherFromJson(JsonDocument& doc) {
  weatherAvailable = doc["weatherAvailable"] | false;
  isRaining = doc["isRaining"] | true;

  weatherDescription =
    doc["weatherDescription"] | "Weather unavailable";
}

// ==========================================
// TIMER STATUS
// ==========================================

void updateTimerStatus() {
  unsigned long now = millis();

  if (!autoMode && pumpState) {
    timerState = "MANUAL";
    timerRemainingMs = 0;
    return;
  }

  if (automaticWateringActive) {
    unsigned long elapsed = now - wateringStartedAt;

    if (elapsed >= WATER_DURATION) {
      timerRemainingMs = 0;
    } else {
      timerRemainingMs = WATER_DURATION - elapsed;
    }

    timerState = "WATERING";
    return;
  }

  if (cooldownActive) {
    unsigned long elapsed = now - cooldownStartedAt;

    if (elapsed >= COOLDOWN_DURATION) {
      timerRemainingMs = 0;
    } else {
      timerRemainingMs = COOLDOWN_DURATION - elapsed;
    }

    timerState = "COOLDOWN";
    return;
  }

  timerState = "IDLE";
  timerRemainingMs = 0;
}

// ==========================================
// STOP AUTOMATIC WATERING
// ==========================================

void stopAutomaticWatering() {
  setPump(false);

  automaticWateringActive = false;

  cooldownActive = true;
  cooldownStartedAt = millis();

  Serial.println("Automatic watering stopped.");
  Serial.println("Cooldown started.");
}

// ==========================================
// MANUAL COMMAND HANDLING
// ==========================================

void processManualCommand(
  const String& command,
  const String& commandId
) {
  if (command == "on") {
    automaticWateringActive = false;
    cooldownActive = false;

    setPump(true);

    Serial.println("Manual pump ON command received.");
  }

  else if (command == "off") {
    automaticWateringActive = false;

    setPump(false);

    Serial.println("Pump OFF command received.");
  }

  lastProcessedCommandId = commandId;
}

// ==========================================
// CHECK BACKEND COMMANDS
// ==========================================

void checkCommands() {
  String response;

  if (!backendRequest(
        "/commands",
        "GET",
        "",
        response
      )) {
    Serial.println("Could not retrieve commands.");
    return;
  }

  JsonDocument doc;

  DeserializationError error =
    deserializeJson(doc, response);

  if (error) {
    Serial.println("Command JSON parsing failed.");
    return;
  }

  String receivedMode = doc["mode"] | "manual";

  bool previousAutoMode = autoMode;

  if (receivedMode == "auto") {
    autoMode = true;
  } else {
    autoMode = false;
  }

  // Stop the pump when changing operating modes.
  if (previousAutoMode != autoMode) {
    setPump(false);
    automaticWateringActive = false;
    cooldownActive = false;

    Serial.print("Operating mode changed to: ");
    Serial.println(autoMode ? "AUTO" : "MANUAL");
  }

  updateWeatherFromJson(doc);

  String commandId = "";

  if (!doc["commandId"].isNull()) {
    commandId = doc["commandId"].as<String>();
  }

  String command = doc["manualCommand"] | "";

  // Process each queued command only once.
  if (commandId.length() > 0 &&
      commandId != lastProcessedCommandId) {

    if (command == "on" || command == "off") {
      processManualCommand(command, commandId);
    }
  }
}

// ==========================================
// AUTOMATIC WATERING
// ==========================================

bool anyZoneNeedsWater() {
  for (int i = 0; i < 3; i++) {
    if (!SENSOR_ENABLED[i]) {
      continue;
    }

    if (zones[i].connected &&
        zones[i].moisture < MOISTURE_THRESHOLD[i]) {
      return true;
    }
  }

  return false;
}

void automaticWatering() {
  if (!autoMode) {
    return;
  }

  if (WiFi.status() != WL_CONNECTED) {
    if (pumpState || automaticWateringActive) {
      setPump(false);
      automaticWateringActive = false;
    }
    return;
  }

  // Weather must be available and dry.
  // Otherwise automatic watering is blocked.
  if (!weatherAvailable || isRaining) {
    if (automaticWateringActive) {
      stopAutomaticWatering();
    }
    return;
  }

  unsigned long now = millis();

  // Currently watering.
  if (automaticWateringActive) {
    if (now - wateringStartedAt >= WATER_DURATION) {
      stopAutomaticWatering();
    }
    return;
  }

  // Cooldown period.
  if (cooldownActive) {
    if (now - cooldownStartedAt < COOLDOWN_DURATION) {
      return;
    }

    cooldownActive = false;
    Serial.println("Cooldown completed.");
  }

  // Start one shared pump cycle if any enabled zone needs water.
  if (anyZoneNeedsWater()) {
    automaticWateringActive = true;
    wateringStartedAt = now;

    setPump(true);

    Serial.println("Automatic watering started.");
  }
}

// ==========================================
// SEND TELEMETRY TO BACKEND
// ==========================================

void sendTelemetry() {
  JsonDocument doc;

  doc["pumpState"] = pumpState;
  doc["mode"] = autoMode ? "auto" : "manual";
  doc["uptime"] = millis() / 1000;
  doc["ip"] = espIp;

  doc["timerState"] = timerState;
  doc["timerRemainingMs"] = timerRemainingMs;

  doc["lastCommandId"] = lastProcessedCommandId;

  JsonArray zoneArray = doc["zones"].to<JsonArray>();

  for (int i = 0; i < 3; i++) {
    JsonObject zone = zoneArray.add<JsonObject>();

    zone["zone"] = i + 1;
    zone["raw"] = zones[i].raw;
    zone["percentage"] = zones[i].moisture;
    zone["connected"] = zones[i].connected;
    zone["sensorConnected"] = zones[i].connected;
    zone["relayOn"] = pumpState;
  }

  String body;
  serializeJson(doc, body);

  String response;

  if (backendRequest(
        "/telemetry",
        "POST",
        body,
        response
      )) {
    Serial.println("Telemetry sent.");
  } else {
    Serial.println("Telemetry failed.");
  }
}

// ==========================================
// SETUP
// ==========================================

void setup() {
  Serial.begin(115200);
  delay(1000);

  Serial.println();
  Serial.println("================================");
  Serial.println("       AGRISMART ESP32");
  Serial.println("================================");

  // Configure relay output.
  pinMode(RELAY_PIN, OUTPUT);

  // Start with pump OFF.
  setPump(false);

  // Configure analog resolution.
  analogReadResolution(12);

  // ESP32 ADC input attenuation.
  for (int i = 0; i < 3; i++) {
    pinMode(SENSOR_PINS[i], INPUT);
    analogSetPinAttenuation(
      SENSOR_PINS[i],
      ADC_11db
    );
  }

  connectWiFi();

  readSensors();

  Serial.println("Setup completed.");
}

// ==========================================
// MAIN LOOP
// ==========================================

void loop() {
  unsigned long now = millis();

  // Reconnect WiFi if necessary.
  if (WiFi.status() != WL_CONNECTED) {
    setPump(false);
    automaticWateringActive = false;

    if (now - lastCommandCheck >= 10000) {
      lastCommandCheck = now;
      connectWiFi();
    }

    delay(10);
    return;
  }

  // Read soil sensors.
  if (now - lastSensorRead >= SENSOR_INTERVAL) {
    lastSensorRead = now;
    readSensors();
  }

  // Retrieve backend commands.
  if (now - lastCommandCheck >= COMMAND_INTERVAL) {
    lastCommandCheck = now;
    checkCommands();
  }

  // Run automatic watering logic.
  automaticWatering();

  // Update countdown.
  updateTimerStatus();

  // Send telemetry.
  if (now - lastTelemetry >= TELEMETRY_INTERVAL) {
    lastTelemetry = now;
    sendTelemetry();
  }

  delay(10);
}
