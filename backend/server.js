
// AgriSmart Node.js backend
// Render deployment
// Node.js 20+

require("dotenv").config();

const express = require("express");
const cors = require("cors");

const app = express();
const PORT = Number(process.env.PORT || 3000);

const WEATHER_API_KEY = process.env.OPENWEATHER_API_KEY || "";
const WEATHER_CITY = process.env.WEATHER_CITY || "Romblon,PH";
const WEATHER_REFRESH_MS = 10 * 60 * 1000;

app.use(cors({ origin: true }));
app.use(express.json({ limit: "100kb" }));

const state = {
  lastTelemetryAt: 0,
  ip: "--",
  uptime: 0,
  pumpState: false,
  mode: "auto",

  zones: [
    { zone: 1, connected: false, percentage: null, raw: null, threshold: 45, relayOn: false },
    { zone: 2, connected: false, percentage: null, raw: null, threshold: 55, relayOn: false },
    { zone: 3, connected: false, percentage: null, raw: null, threshold: 60, relayOn: false }
  ],

  manualCommand: "",
  weatherAvailable: false,
  rainDetected: true,
  weatherDescription: "Weather not checked",
  weatherCheckedAt: null
};

function isDeviceOnline() {
  return (
    state.lastTelemetryAt > 0 &&
    Date.now() - state.lastTelemetryAt < 12000
  );
}

// ---------------- WEATHER ----------------

async function updateWeather() {
  if (!WEATHER_API_KEY) {
    state.weatherAvailable = false;
    state.rainDetected = true;
    state.weatherDescription = "Missing OpenWeatherMap API key";
    return;
  }

  try {
    const url = new URL(
      "https://api.openweathermap.org/data/2.5/weather"
    );

    url.searchParams.set("q", WEATHER_CITY);
    url.searchParams.set("appid", WEATHER_API_KEY);
    url.searchParams.set("units", "metric");

    const response = await fetch(url);

    if (!response.ok) {
      throw new Error(`Weather API HTTP ${response.status}`);
    }

    const data = await response.json();

    const conditions = (data.weather || []).map(item =>
      String(item.main || "").toLowerCase()
    );

    const hasRainField =
      Boolean(data.rain) || Boolean(data.snow);

    const rainyCondition = conditions.some(condition =>
      ["rain", "drizzle", "thunderstorm", "snow"].includes(condition)
    );

    state.weatherAvailable = true;
    state.rainDetected = hasRainField || rainyCondition;

    state.weatherDescription =
      data.weather?.[0]?.description || "Weather available";

    state.weatherCheckedAt = new Date().toISOString();

  } catch (error) {
    state.weatherAvailable = false;
    state.rainDetected = true;
    state.weatherDescription =
      `Weather unavailable: ${error.message}`;

    state.weatherCheckedAt = new Date().toISOString();

    console.error(state.weatherDescription);
  }
}

updateWeather();
setInterval(updateWeather, WEATHER_REFRESH_MS);

// ---------------- HEALTH ----------------

app.get("/health", (_req, res) => {
  res.json({
    ok: true,
    service: "AgriSmart backend",
    deviceOnline: isDeviceOnline()
  });
});

// ---------------- DASHBOARD STATUS ----------------

app.get("/status", (_req, res) => {
  res.json({
    online: isDeviceOnline(),
    ip: state.ip,
    uptime: state.uptime,
    pumpState: state.pumpState,
    mode: state.mode,
    zones: state.zones,
    weatherAvailable: state.weatherAvailable,
    rainDetected: state.rainDetected,
    weatherDescription: state.weatherDescription,
    weatherCheckedAt: state.weatherCheckedAt
  });
});

// ---------------- MOISTURE ----------------

app.get("/moisture/:zone", (req, res) => {
  const zoneNumber = Number(req.params.zone);

  if (![1, 2, 3].includes(zoneNumber)) {
    return res.status(400).json({
      error: "Zone must be 1, 2, or 3"
    });
  }

  if (!isDeviceOnline()) {
    return res.status(503).json({
      connected: false,
      status: "DEVICE_OFFLINE"
    });
  }

  const zone = state.zones[zoneNumber - 1];

  if (!zone.connected) {
    return res.json({
      connected: false,
      sensorConnected: false,
      status: "NO CONNECTION"
    });
  }

  res.json({
    connected: true,
    sensorConnected: true,
    percentage: zone.percentage,
    raw: zone.raw,
    threshold: zone.threshold,
    relayOn: zone.relayOn
  });
});

// ---------------- MANUAL PUMP CONTROL ----------------

app.post("/pump/:action", (req, res) => {
  const action = String(req.params.action).toLowerCase();

  if (!["on", "off"].includes(action)) {
    return res.status(400).json({
      error: "Use /pump/on or /pump/off"
    });
  }

  if (!isDeviceOnline()) {
    return res.status(503).json({
      error: "ESP32 is offline"
    });
  }

  state.mode = "manual";
  state.manualCommand = action;

  res.json({
    ok: true,
    mode: state.mode,
    commandQueued: action
  });
});

// ---------------- OPERATING MODE ----------------

app.post("/mode/:mode", (req, res) => {
  const mode = String(req.params.mode).toLowerCase();

  if (!["auto", "manual"].includes(mode)) {
    return res.status(400).json({
      error: "Mode must be auto or manual"
    });
  }

  state.mode = mode;

  if (mode === "auto") {
    state.manualCommand = "off";
  } else {
    state.manualCommand = "";
  }

  res.json({
    ok: true,
    mode: state.mode
  });
});

// ---------------- ESP32 COMMANDS ----------------

app.get("/commands", (_req, res) => {
  const payload = {
    mode: state.mode,
    manualCommand: state.manualCommand,
    weatherAvailable: state.weatherAvailable,
    rainDetected: state.rainDetected
  };

  // Deliver each command once.
  state.manualCommand = "";

  res.json(payload);
});

// ---------------- ESP32 TELEMETRY ----------------

app.post("/telemetry", (req, res) => {
  const body = req.body || {};

  if (!Array.isArray(body.zones) || body.zones.length !== 3) {
    return res.status(400).json({
      error: "Expected exactly three zone readings"
    });
  }

  state.lastTelemetryAt = Date.now();
  state.ip = String(body.ip || "--");
  state.uptime = Number(body.uptime || 0);
  state.pumpState = Boolean(body.pumpState);

  // Do not overwrite state.mode here.
  // The dashboard/backend is the source of operating-mode commands.

  state.zones = body.zones.map((zone, index) => {
    const connected = zone.connected === true;
    const percentage = Number(zone.percentage);
    const raw = Number(zone.raw);

    return {
      zone: index + 1,
      connected,

      percentage:
        connected && Number.isFinite(percentage)
          ? Math.max(0, Math.min(100, percentage))
          : null,

      raw: Number.isFinite(raw) ? raw : null,

      threshold: Number(
        zone.threshold || [45, 55, 60][index]
      ),

      relayOn: Boolean(zone.relayOn)
    };
  });

  res.json({ ok: true });
});

// ---------------- START SERVER ----------------

app.listen(PORT, "0.0.0.0", () => {
  console.log(`AgriSmart backend running on port ${PORT}`);
  console.log(`Weather city: ${WEATHER_CITY}`);
});
