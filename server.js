// AgriSmart Node.js backend
// Node.js 20+ recommended. Receives ESP32 telemetry and serves the dashboard API.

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
  return state.lastTelemetryAt > 0 && Date.now() - state.lastTelemetryAt < 12000;
}

async function updateWeather() {
  if (!WEATHER_API_KEY) {
    state.weatherAvailable = false;
    state.rainDetected = true;
    state.weatherDescription = "Missing OpenWeatherMap API key";
    return;
  }

  try {
    const url = new URL("https://api.openweathermap.org/data/2.5/weather");
    url.searchParams.set("q", WEATHER_CITY);
    url.searchParams.set("appid", WEATHER_API_KEY);
    url.searchParams.set("units", "metric");

    const response = await fetch(url);
    if (!response.ok) throw new Error(`Weather API HTTP ${response.status}`);

    const data = await response.json();
    const conditions = (data.weather || []).map(x => String(x.main || "").toLowerCase());
    const hasRainField = Boolean(data.rain);
    const rainyCondition = conditions.some(x =>
      ["rain", "drizzle", "thunderstorm"].includes(x)
    );

    state.weatherAvailable = true;
    state.rainDetected = hasRainField || rainyCondition;
    state.weatherDescription = (data.weather && data.weather[0] && data.weather[0].description)
      ? data.weather[0].description
      : "Weather available";
    state.weatherCheckedAt = new Date().toISOString();
  } catch (error) {
    state.weatherAvailable = false;
    state.rainDetected = true; // fail-safe: do not water when weather cannot be verified
    state.weatherDescription = `Weather unavailable: ${error.message}`;
    state.weatherCheckedAt = new Date().toISOString();
    console.error(state.weatherDescription);
  }
}

updateWeather();
setInterval(updateWeather, WEATHER_REFRESH_MS);

// Health endpoint
app.get("/health", (_req, res) => {
  res.json({ ok: true, service: "AgriSmart backend", deviceOnline: isDeviceOnline() });
});

// Existing dashboard API: /status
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

// Existing dashboard API: /moisture/1, /moisture/2, /moisture/3
app.get("/moisture/:zone", (req, res) => {
  const zoneNumber = Number(req.params.zone);
  if (![1, 2, 3].includes(zoneNumber)) {
    return res.status(400).json({ error: "Zone must be 1, 2, or 3" });
  }

  const zone = state.zones[zoneNumber - 1];
  if (!isDeviceOnline()) {
    return res.status(503).json({ connected: false, status: "DEVICE_OFFLINE" });
  }

  if (!zone.connected) {
    return res.json({ connected: false, sensorConnected: false, status: "NO CONNECTION" });
  }

  return res.json({
    connected: true,
    sensorConnected: true,
    percentage: zone.percentage,
    raw: zone.raw,
    threshold: zone.threshold,
    relayOn: zone.relayOn
  });
});

// Existing dashboard API: /pump/on and /pump/off
app.post("/pump/:state", (req, res) => {
  const action = String(req.params.state).toLowerCase();
  if (!["on", "off"].includes(action)) {
    return res.status(400).json({ error: "Use /pump/on or /pump/off" });
  }
  if (!isDeviceOnline()) {
    return res.status(503).json({ error: "ESP32 is offline" });
  }

  state.mode = "manual";
  state.manualCommand = action;
  res.json({ ok: true, mode: state.mode, commandQueued: action });
});

// Optional mode endpoints for future dashboard buttons or testing.
app.post("/mode/:mode", (req, res) => {
  const mode = String(req.params.mode).toLowerCase();
  if (!["auto", "manual"].includes(mode)) {
    return res.status(400).json({ error: "Mode must be auto or manual" });
  }
  state.mode = mode;
  state.manualCommand = mode === "auto" ? "off" : "";
  res.json({ ok: true, mode: state.mode });
});

// ESP32 polls this endpoint for pending commands and weather status.
app.get("/commands", (_req, res) => {
  const payload = {
    mode: state.mode,
    manualCommand: state.manualCommand,
    weatherAvailable: state.weatherAvailable,
    rainDetected: state.rainDetected
  };
  state.manualCommand = ""; // deliver each manual command once
  res.json(payload);
});

// ESP32 sends readings here.
app.post("/telemetry", (req, res) => {
  const body = req.body || {};
  if (!Array.isArray(body.zones) || body.zones.length !== 3) {
    return res.status(400).json({ error: "Expected exactly three zone readings" });
  }

  state.lastTelemetryAt = Date.now();
  state.ip = String(body.ip || "--");
  state.uptime = Number(body.uptime || 0);
  state.pumpState = Boolean(body.pumpState);
  state.mode = body.mode === "manual" ? "manual" : "auto";

  state.zones = body.zones.map((z, index) => {
    const connected = z.connected === true;
    const percentage = Number(z.percentage);
    return {
      zone: index + 1,
      connected,
      percentage: connected && Number.isFinite(percentage)
        ? Math.max(0, Math.min(100, percentage))
        : null,
      raw: Number.isFinite(Number(z.raw)) ? Number(z.raw) : null,
      threshold: Number(z.threshold || [45, 55, 60][index]),
      relayOn: Boolean(z.relayOn)
    };
  });

  res.json({ ok: true });
});

app.listen(PORT, "0.0.0.0", () => {
  console.log(`AgriSmart backend running at http://localhost:${PORT}`);
  console.log(`Weather city: ${WEATHER_CITY}`);
  console.log("Set ESP32 BACKEND_URL to this computer's LAN IP, not localhost.");
});
