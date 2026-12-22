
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

  pendingCommand: null,
  acknowledgedCommandId: "0"
};

function deviceOnline() {
  return (
    state.lastTelemetryAt > 0 &&
    Date.now() - state.lastTelemetryAt < 15000
  );
}

function queueCommand(action) {
  if (state.pendingCommand) {
    return null;
  }

  const command = {
    id: String(nextCommandId++),
    action,
    requestedAt: Date.now()
  };

  state.pendingCommand = command;
  return command;
}

// ==========================================
// HEALTH
// ==========================================

app.get("/health", (_req, res) => {
  res.json({
    ok: true,
    service: "AgriSmart backend",
    deviceOnline: deviceOnline()
  });
});

// ==========================================
// STATUS
// ==========================================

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

    pendingCommandId: state.pendingCommand?.id || null,
    pendingCommand: state.pendingCommand?.action || null,

    acknowledgedCommandId: state.acknowledgedCommandId,
    lastCommandId: state.acknowledgedCommandId
  });
});

// ==========================================
// ESP32 COMMANDS
// ==========================================

app.get("/commands", (_req, res) => {
  res.json({
    mode: state.mode,
    commandId: state.pendingCommand?.id || "0",
    manualCommand: state.pendingCommand?.action || ""
  });
});

// ==========================================
// RELAY CONTROL
// ==========================================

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

  // Relay commands do not change operating mode.
  const command = queueCommand(action);

  if (!command) {
    return res.status(409).json({
      ok: false,
      error: "Another command is awaiting ESP32 confirmation."
    });
  }

  res.json({
    ok: true,
    commandQueued: action,
    commandId: command.id
  });
});

// ==========================================
// OPERATING MODE
// ==========================================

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

  if (state.pendingCommand) {
    return res.status(409).json({
      ok: false,
      error: "Wait for the pending command to be confirmed."
    });
  }

  const previousMode = state.mode;

  state.mode = mode;

  const command = queueCommand("mode");

  if (!command) {
    state.mode = previousMode;

    return res.status(409).json({
      ok: false,
      error: "Could not queue mode change."
    });
  }

  res.json({
    ok: true,
    mode,
    commandQueued: "mode",
    commandId: command.id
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

  if (!deviceOnline()) {
    return res.status(503).json({
      error: "ESP32 is offline"
    });
  }

  res.json(state.zones[number - 1]);
});

// ==========================================
// TELEMETRY
// ==========================================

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

  // Do not overwrite a requested mode before the ESP32
  // has received and acknowledged its mode command.
  if (
    !state.pendingCommand ||
    state.pendingCommand.action !== "mode"
  ) {
    state.mode =
      body.mode === "auto" ? "auto" : "manual";
  }

  state.timerState = String(body.timerState || "IDLE");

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

  // Only acknowledge the exact pending command.
  if (
    state.pendingCommand &&
    acknowledgedId === state.pendingCommand.id
  ) {
    state.acknowledgedCommandId = acknowledgedId;
    state.pendingCommand = null;
  }

  res.json({
    ok: true,
    acknowledgedCommandId: state.acknowledgedCommandId,
    pendingCommandId: state.pendingCommand?.id || null
  });
});

// ==========================================
// START SERVER
// ==========================================

app.listen(PORT, "0.0.0.0", () => {
  console.log(`AgriSmart backend running on port ${PORT}`);
});
