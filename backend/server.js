
require("dotenv").config();

const express = require("express");
const cors = require("cors");

const app = express();
const PORT = Number(process.env.PORT || 3000);

app.use(cors({ origin: true }));
app.use(express.json({ limit: "100kb" }));

let nextCommandId = Date.now();

const state = {
  lastTelemetryAt: 0,
  ip: "--",
  uptime: 0,

  relayState: false,
  mode: "manual",

  timerState: "IDLE",
  timerRemainingMs: 0,
  cooldownRemainingMs: 0,

  zones: [
    { zone: 1, connected: false, percentage: null, raw: null, threshold: 45 },
    { zone: 2, connected: false, percentage: null, raw: null, threshold: 55 },
    { zone: 3, connected: false, percentage: null, raw: null, threshold: 60 }
  ],

  command: null
};

function deviceOnline() {
  return (
    state.lastTelemetryAt > 0 &&
    Date.now() - state.lastTelemetryAt < 15000
  );
}

function queueCommand(action) {
  state.command = {
    id: nextCommandId++,
    action
  };
}

app.get("/health", (_req, res) => {
  res.json({
    ok: true,
    service: "AgriSmart backend",
    deviceOnline: deviceOnline()
  });
});

app.get("/status", (_req, res) => {
  res.json({
    online: deviceOnline(),
    ip: state.ip,
    uptime: state.uptime,
    relayState: state.relayState,
    mode: state.mode,
    timerState: state.timerState,
    timerRemainingMs: state.timerRemainingMs,
    cooldownRemainingMs: state.cooldownRemainingMs,
    zones: state.zones,
    lastCommandId: state.command?.id || 0
  });
});

app.get("/commands", (_req, res) => {
  res.json({
    mode: state.mode,
    commandId: state.command?.id || 0,
    manualCommand: state.command?.action || ""
  });
});

app.post("/relay/:action", (req, res) => {
  const action = String(req.params.action).toLowerCase();

  if (!["on", "off"].includes(action)) {
    return res.status(400).json({
      ok: false,
      error: "Use /relay/on or /relay/off"
    });
  }

  if (!deviceOnline()) {
    return res.status(503).json({
      ok: false,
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

app.post("/mode/:mode", (req, res) => {
  const mode = String(req.params.mode).toLowerCase();

  if (!["auto", "manual"].includes(mode)) {
    return res.status(400).json({
      ok: false,
      error: "Mode must be auto or manual"
    });
  }

  if (!deviceOnline()) {
    return res.status(503).json({
      ok: false,
      error: "ESP32 is offline"
    });
  }

  state.mode = mode;
  queueCommand("off");

  res.json({
    ok: true,
    mode,
    commandQueued: "off",
    commandId: state.command.id
  });
});

app.get("/moisture/:zone", (req, res) => {
  const number = Number(req.params.zone);

  if (![1, 2, 3].includes(number)) {
    return res.status(400).json({
      error: "Invalid zone"
    });
  }

  if (!deviceOnline()) {
    return res.status(503).json({
      error: "ESP32 is offline"
    });
  }

  res.json(state.zones[number - 1]);
});

app.post("/telemetry", (req, res) => {
  const body = req.body || {};

  if (!Array.isArray(body.zones) || body.zones.length !== 3) {
    return res.status(400).json({
      ok: false,
      error: "Expected exactly three sensor readings"
    });
  }

  state.lastTelemetryAt = Date.now();
  state.ip = String(body.ip || "--");
  state.uptime = Number(body.uptime || 0);

  state.relayState = body.relayState === true;

  state.mode =
    body.mode === "auto" ? "auto" : "manual";

  state.timerState =
    String(body.timerState || "IDLE");

  state.timerRemainingMs = Math.max(
    0,
    Number(body.timerRemainingMs || 0)
  );

  state.cooldownRemainingMs = Math.max(
    0,
    Number(body.cooldownRemainingMs || 0)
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
      )
    };
  });

  const acknowledgedId = String(body.lastCommandId || "0");

  if (
    state.command &&
    acknowledgedId === String(state.command.id)
  ) {
    state.command = null;
  }

  res.json({
    ok: true,
    acknowledgedCommandId: acknowledgedId
  });
});

app.listen(PORT, "0.0.0.0", () => {
  console.log(`AgriSmart backend running on port ${PORT}`);
});
