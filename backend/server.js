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

// Use a timestamp-based starting ID to reduce collisions
// when the Render service restarts.
let nextCommandId = Date.now();

const state = {
  lastTelemetryAt: 0,
  ip: "--",
  uptime: 0,

  relayState: false,
  mode: "auto",

  timerState: "IDLE",
  timerRemainingMs: 0,
  lastCommandId: 0,

  zones: [
    {
      zone: 1,
      connected: false,
      percentage: null,
      raw: null,
      threshold: 45,
      relayOn: false
    },
    {
      zone: 2,
      connected: false,
      percentage: null,
      raw: null,
      threshold: 55,
      relayOn: false
    },
    {
      zone: 3,
      connected: false,
      percentage: null,
      raw: null,
      threshold: 60,
      relayOn: false
    }
  ],

  command: null,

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

function queueCommand(action) {
  state.command = {
    id: nextCommandId++,
    action
  };
}

async function updateWeather() {
  if (!WEATHER_API_KEY) {
    state.weatherAvailable = false;
    state.rainDetected = true;
    state.weatherDescription = "Missing weather API key";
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

    const rainy =
      Boolean(data.rain) ||
      Boolean(data.snow) ||
      conditions.some(condition =>
        ["rain", "drizzle", "thunderstorm", "snow"].includes(condition)
      );

    state.weatherAvailable = true;
    state.rainDetected = rainy;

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

// ==========================================
// HEALTH
// ==========================================

app.get("/health", (_req, res) => {
  res.json({
    ok: true,
    service: "AgriSmart backend",
    deviceOnline: isDeviceOnline()
  });
});

// ==========================================
// DASHBOARD STATUS
// ==========================================

app.get("/status", (_req, res) => {
  res.json({
    online: isDeviceOnline(),

    ip: state.ip,
    uptime: state.uptime,

    relayState: state.relayState,
    mode: state.mode,

    timerState: state.timerState,
    timerRemainingMs: state.timerRemainingMs,

    lastCommandId: state.lastCommandId,

    zones: state.zones,

    weatherAvailable: state.weatherAvailable,
    rainDetected: state.rainDetected,
    weatherDescription: state.weatherDescription,
    weatherCheckedAt: state.weatherCheckedAt
  });
});

// ==========================================
// MOISTURE
// ==========================================

app.get("/moisture/:zone", (req, res) => {
  const number = Number(req.params.zone);

  if (![1, 2, 3].includes(number)) {
    return res.status(400).json({
      error: "Invalid zone"
    });
  }

  if (!isDeviceOnline()) {
    return res.status(503).json({
      error: "ESP32 offline"
    });
  }

  res.json(state.zones[number - 1]);
});

// ==========================================
// MANUAL RELAY CONTROL
// ==========================================

app.post("/relay/:action", (req, res) => {
  const action = String(req.params.action).toLowerCase();

  if (!["on", "off"].includes(action)) {
    return res.status(400).json({
      error: "Use /relay/on or /relay/off"
    });
  }

  if (!isDeviceOnline()) {
    return res.status(503).json({
      error: "ESP32 is offline"
    });
  }

  state.mode = "manual";

  queueCommand(action);

  res.json({
    ok: true,
    mode: state.mode,
    commandQueued: action,
    commandId: state.command.id
  });
});

// ==========================================
// OPERATING MODE
// ==========================================

app.post("/mode/:mode", (req, res) => {
  const mode = String(req.params.mode).toLowerCase();

  if (!["auto", "manual"].includes(mode)) {
    return res.status(400).json({
      error: "Mode must be auto or manual"
    });
  }

  if (!isDeviceOnline()) {
    return res.status(503).json({
      error: "ESP32 is offline"
    });
  }

  state.mode = mode;

  // Turn the relay OFF when changing modes.
  queueCommand("off");

  res.json({
    ok: true,
    mode: state.mode,
    commandQueued: "off",
    commandId: state.command.id
  });
});

// ==========================================
// ESP32 COMMAND POLLING
// ==========================================

app.get("/commands", (_req, res) => {
  res.json({
    mode: state.mode,

    commandId: state.command?.id || 0,
    manualCommand: state.command?.action || "",

    weatherAvailable: state.weatherAvailable,
    rainDetected: state.rainDetected,
    weatherDescription: state.weatherDescription
  });

  // Keep pending commands until ESP32 acknowledges them.
});

// ==========================================
// ESP32 TELEMETRY
// ==========================================

app.post("/telemetry", (req, res) => {
  const body = req.body || {};

  if (!Array.isArray(body.zones) || body.zones.length !== 3) {
    return res.status(400).json({
      error: "Expected exactly three sensor readings"
    });
  }

  state.lastTelemetryAt = Date.now();

  state.ip = String(body.ip || "--");
  state.uptime = Number(body.uptime || 0);

  // Only the commanded software state is reported here.
  state.relayState = body.relayState === true;

  state.timerState = String(body.timerState || "IDLE");

  state.timerRemainingMs = Math.max(
    0,
    Number(body.timerRemainingMs || 0)
  );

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

      relayOn: state.relayState
    };
  });

  // Acknowledge only the matching queued command.
  const acknowledgedId = Number(body.lastCommandId || 0);

  state.lastCommandId = acknowledgedId;

  if (
    state.command &&
    acknowledgedId === state.command.id
  ) {
    state.command = null;

    console.log(
      `Command ${acknowledgedId} acknowledged by ESP32.`
    );
  }

  res.json({
    ok: true,
    relayState: state.relayState,
    acknowledgedCommandId: acknowledgedId
  });
});

// ==========================================
// SERVER
// ==========================================

app.listen(PORT, "0.0.0.0", () => {
  console.log(`AgriSmart backend running on port ${PORT}`);
  console.log(`Weather city: ${WEATHER_CITY}`);
});
