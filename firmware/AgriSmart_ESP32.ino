
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <math.h>

// ==========================================
// WIFI CONFIGURATION
// ==========================================

const char* WIFI_SSID = "YOUR_WIFI_NAME";
const char* WIFI_PASSWORD = "YOUR_WIFI_PASSWORD";

// ==========================================
// BACKEND CONFIGURATION
// ==========================================

const char* BACKEND_URL =
  "https://this-f-plant-has-too-much-work-dashboard.onrender.com";

// ==========================================
// HARDWARE PINS
// ==========================================

// Soil moisture sensors
const int SENSOR_PINS[3] = {35, 34, 33};

// Shared pump relay: IN1
const int RELAY_PIN = 25;

// Relay polarity.
//
// This is provisionally set to active HIGH because
// you reported that the physical relay state and
// backend pumpState do not match.
//
// Test with the pump disconnected.
// If the relay operates in reverse, change this to true.
const bool RELAY_ACTIVE_LOW = false;

// ==========================================
// SENSOR CALIBRATION
// ==========================================

const int DRY_VALUE[3] = {
  3245, 3170, 1137
};

const int WET_VALUE[3] = {
  822, 702, 0
};

const int MOISTURE_THRESHOLD[3] = {
  45, 55, 60
};

// Set false if a sensor is intentionally disconnected.
const bool SENSOR_ENABLED[3] = {
  true, true, true
};

// ==========================================
// TIMING
// ==========================================

const unsigned long SENSOR_INTERVAL = 3000;
const unsigned long COMMAND_INTERVAL = 3000;
const unsigned long TELEMETRY_INTERVAL = 5000;

const unsigned long WATER_DURATION =
  2UL * 60UL * 1000UL;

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
bool cooldownActive = false;

unsigned long wateringStartedAt = 0;
unsigned long cooldownStartedAt = 0;

unsigned long lastSensorRead = 0;
unsigned long lastCommandCheck = 0;
unsigned long lastTelemetry = 0;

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

  int output;

  if (RELAY_ACTIVE_LOW) {
    output = on ? LOW : HIGH;
  } else {
    output = on ? HIGH : LOW;
  }

  digitalWrite(RELAY_PIN, output);

  // Read back the GPIO output level.
  int actualOutput = digitalRead(RELAY_PIN);

  // Update software state based on the output level.
  pumpState = (actualOutput == output);

  Serial.println();
  Serial.println("========== RELAY STATUS ==========");

  Serial.print("Requested state: ");
  Serial.println(on ? "ON" : "OFF");

  Serial.print("GPIO 25 output: ");
  Serial.println(actualOutput == HIGH ? "HIGH" : "LOW");

  Serial.print("Software pump state: ");
  Serial.println(pumpState ? "ON" : "OFF");

  Serial.println("==================================");
}

// ==========================================
// WIFI CONNECTION
// ==========================================

void connectWiFi() {

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  Serial.print("Connecting to WiFi");

  unsigned long started = millis();

  while (
    WiFi.status() != WL_CONNECTED &&
    millis() - started < 20000
  ) {
    delay(500);
    Serial.print(".");
  }

  Serial.println();

  if (WiFi.status() == WL_CONNECTED) {

    espIp = WiFi.localIP().toString();

    Serial.println("WiFi connected.");

    Serial.print("IP address: ");
    Serial.println(espIp);

  } else {

    Serial.println("WiFi connection failed.");
  }
}

// ==========================================
// HTTPS REQUEST
// ==========================================

bool backendRequest(
  const String& path,
  const String& method,
  const String& body,
  String& response
) {

  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("WiFi disconnected.");
    return false;
  }

  WiFiClientSecure client;

  // Temporary testing only.
  // Production deployment should validate the server certificate.
  client.setInsecure();

  HTTPClient http;

  String url = String(BACKEND_URL) + path;

  Serial.print("Request: ");
  Serial.println(url);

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

    http.addHeader(
      "Content-Type",
      "application/json"
    );

    httpCode = http.POST(body);
  }

  Serial.print("HTTP response code: ");
  Serial.println(httpCode);

  if (httpCode > 0) {

    response = http.getString();

    Serial.print("Response: ");
    Serial.println(response);

  } else {

    Serial.print("HTTP error: ");
    Serial.println(http.errorToString(httpCode));
  }

  http.end();

  return httpCode >= 200 && httpCode < 300;
}

// ==========================================
// MOISTURE CALCULATION
// ==========================================

int calculateMoisture(
  int raw,
  int dryValue,
  int wetValue
) {

  if (dryValue == wetValue) {
    return 0;
  }

  float percentage =
    ((float)(dryValue - raw) /
    (float)(dryValue - wetValue)) * 100.0;

  percentage = constrain(percentage, 0.0f, 100.0f);

  return (int)round(percentage);
}

// ==========================================
// READ SOIL SENSORS
// ==========================================

void readSensors() {

  Serial.println();
  Serial.println("========== SENSOR READINGS ==========");

  for (int i = 0; i < 3; i++) {

    if (!SENSOR_ENABLED[i]) {

      zones[i].connected = false;
      zones[i].raw = 0;
      zones[i].moisture = 0;

      continue;
    }

    int reading = analogRead(SENSOR_PINS[i]);

    zones[i].raw = reading;

    // Analog ADC readings alone cannot reliably
    // determine whether a sensor is disconnected.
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

  Serial.println("=====================================");
}

// ==========================================
// WEATHER PARSING
// ==========================================

void updateWeatherFromJson(JsonDocument& doc) {

  weatherAvailable =
    doc["weatherAvailable"] | false;

  // Support either backend field name.
  if (!doc["rainDetected"].isNull()) {

    isRaining = doc["rainDetected"].as<bool>();

  } else {

    isRaining = doc["isRaining"] | true;
  }

  weatherDescription =
    doc["weatherDescription"] |
    "Weather unavailable";

  Serial.println();
  Serial.println("========== WEATHER STATUS ==========");

  Serial.print("Available: ");
  Serial.println(weatherAvailable ? "YES" : "NO");

  Serial.print("Rain detected: ");
  Serial.println(isRaining ? "YES" : "NO");

  Serial.print("Description: ");
  Serial.println(weatherDescription);

  Serial.println("====================================");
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

    unsigned long elapsed =
      now - wateringStartedAt;

    timerRemainingMs =
      elapsed >= WATER_DURATION
      ? 0
      : WATER_DURATION - elapsed;

    timerState = "WATERING";

    return;
  }

  if (cooldownActive) {

    unsigned long elapsed =
      now - cooldownStartedAt;

    timerRemainingMs =
      elapsed >= COOLDOWN_DURATION
      ? 0
      : COOLDOWN_DURATION - elapsed;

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
// PROCESS MANUAL COMMAND
// ==========================================

void processManualCommand(
  const String& command,
  const String& commandId
) {

  Serial.println();
  Serial.println("========== PROCESSING COMMAND ==========");

  Serial.print("Command ID: ");
  Serial.println(commandId);

  Serial.print("Command: ");
  Serial.println(command);

  if (command == "on") {

    automaticWateringActive = false;
    cooldownActive = false;

    setPump(true);

    Serial.println("Manual pump ON.");

  } else if (command == "off") {

    automaticWateringActive = false;

    setPump(false);

    Serial.println("Manual pump OFF.");
  }

  // Acknowledge only after processing.
  lastProcessedCommandId = commandId;

  Serial.print("Acknowledged command: ");
  Serial.println(lastProcessedCommandId);

  Serial.println("=========================================");
}

// ==========================================
// CHECK BACKEND COMMANDS
// ==========================================

void checkCommands() {

  String response;

  Serial.println();
  Serial.println("Checking backend commands...");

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

    Serial.print("Command JSON error: ");
    Serial.println(error.c_str());

    return;
  }

  Serial.println();
  Serial.println("========== RECEIVED COMMAND DATA ==========");

  Serial.println(response);

  String receivedMode =
    doc["mode"] | "manual";

  bool previousAutoMode = autoMode;

  autoMode = (receivedMode == "auto");

  // Stop pump on operating-mode change.
  if (previousAutoMode != autoMode) {

    setPump(false);

    automaticWateringActive = false;
    cooldownActive = false;

    Serial.print("Mode changed to: ");

    Serial.println(
      autoMode ? "AUTO" : "MANUAL"
    );
  }

  updateWeatherFromJson(doc);

  String commandId = "";

  if (!doc["commandId"].isNull()) {

    commandId =
      doc["commandId"].as<String>();
  }

  String command =
    doc["manualCommand"] | "";

  Serial.print("Received mode: ");
  Serial.println(receivedMode);

  Serial.print("Received command ID: ");
  Serial.println(
    commandId.length() ? commandId : "NONE"
  );

  Serial.print("Received manual command: ");
  Serial.println(
    command.length() ? command : "NONE"
  );

  // Process each queued command once.
  if (
    commandId.length() > 0 &&
    commandId != lastProcessedCommandId
  ) {

    if (command == "on" || command == "off") {

      processManualCommand(command, commandId);

    } else {

      Serial.println(
        "Command ID found, but command is missing or invalid."
      );
    }

  } else if (
    commandId.length() > 0 &&
    commandId == lastProcessedCommandId
  ) {

    Serial.println("Command already processed.");

  } else {

    Serial.println("No pending command.");
  }

  Serial.println("===========================================");
}

// ==========================================
// CHECK IF ANY ZONE NEEDS WATER
// ==========================================

bool anyZoneNeedsWater() {

  for (int i = 0; i < 3; i++) {

    if (!SENSOR_ENABLED[i]) {
      continue;
    }

    if (
      zones[i].connected &&
      zones[i].moisture < MOISTURE_THRESHOLD[i]
    ) {

      Serial.print("Zone ");
      Serial.print(i + 1);

      Serial.println(" needs watering.");

      return true;
    }
  }

  return false;
}

// ==========================================
// AUTOMATIC WATERING
// ==========================================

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
  if (!weatherAvailable || isRaining) {

    if (automaticWateringActive) {

      stopAutomaticWatering();
    }

    return;
  }

  unsigned long now = millis();

  // Currently watering.
  if (automaticWateringActive) {

    if (
      now - wateringStartedAt >= WATER_DURATION
    ) {

      stopAutomaticWatering();
    }

    return;
  }

  // Cooldown period.
  if (cooldownActive) {

    if (
      now - cooldownStartedAt < COOLDOWN_DURATION
    ) {

      return;
    }

    cooldownActive = false;

    Serial.println("Cooldown completed.");
  }

  // Start one shared pump cycle.
  if (anyZoneNeedsWater()) {

    automaticWateringActive = true;
    wateringStartedAt = now;

    setPump(true);

    Serial.println(
      "Automatic watering started."
    );
  }
}

// ==========================================
// SEND TELEMETRY
// ==========================================

void sendTelemetry() {

  JsonDocument doc;

  doc["pumpState"] = pumpState;

  doc["mode"] =
    autoMode ? "auto" : "manual";

  doc["uptime"] =
    millis() / 1000;

  doc["ip"] = espIp;

  doc["timerState"] = timerState;

  doc["timerRemainingMs"] =
    timerRemainingMs;

  doc["lastCommandId"] =
    lastProcessedCommandId;

  JsonArray zoneArray =
    doc["zones"].to<JsonArray>();

  for (int i = 0; i < 3; i++) {

    JsonObject zone =
      zoneArray.add<JsonObject>();

    zone["zone"] = i + 1;

    zone["raw"] = zones[i].raw;

    zone["percentage"] =
      zones[i].moisture;

    zone["connected"] =
      zones[i].connected;

    zone["sensorConnected"] =
      zones[i].connected;

    zone["threshold"] =
      MOISTURE_THRESHOLD[i];

    zone["relayOn"] =
      pumpState;
  }

  String body;

  serializeJson(doc, body);

  String response;

  Serial.println();
  Serial.println("Sending telemetry...");

  if (backendRequest(
    "/telemetry",
    "POST",
    body,
    response
  )) {

    Serial.println("Telemetry successfully sent.");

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

  // Initialize relay in OFF state.
  pinMode(RELAY_PIN, OUTPUT);

  int offOutput =
    RELAY_ACTIVE_LOW ? HIGH : LOW;

  digitalWrite(RELAY_PIN, offOutput);

  pumpState = false;

  // Configure analog resolution.
  analogReadResolution(12);

  for (int i = 0; i < 3; i++) {

    pinMode(SENSOR_PINS[i], INPUT);

    analogSetPinAttenuation(
      SENSOR_PINS[i],
      ADC_11db
    );
  }

  connectWiFi();

  readSensors();

  Serial.println();
  Serial.println("AgriSmart setup completed.");
  Serial.println("Waiting for backend commands...");
}

// ==========================================
// MAIN LOOP
// ==========================================

void loop() {

  unsigned long now = millis();

  // WiFi disconnection fails safe.
  if (WiFi.status() != WL_CONNECTED) {

    if (pumpState || automaticWateringActive) {

      setPump(false);
    }

    automaticWateringActive = false;

    if (
      now - lastCommandCheck >= 10000
    ) {

      lastCommandCheck = now;

      connectWiFi();
    }

    delay(10);

    return;
  }

  // Read sensors.
  if (
    now - lastSensorRead >= SENSOR_INTERVAL
  ) {

    lastSensorRead = now;

    readSensors();
  }

  // Retrieve backend commands.
  if (
    now - lastCommandCheck >= COMMAND_INTERVAL
  ) {

    lastCommandCheck = now;

    checkCommands();
  }

  // Automatic watering.
  automaticWatering();

  // Update timer.
  updateTimerStatus();

  // Send telemetry.
  if (
    now - lastTelemetry >= TELEMETRY_INTERVAL
  ) {

    lastTelemetry = now;

    sendTelemetry();
  }

  delay(10);
}
