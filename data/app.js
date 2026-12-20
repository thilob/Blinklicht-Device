const $ = sel => document.querySelector(sel);
const el = (tag, cls, txt) => {
  const n = document.createElement(tag);
  if (cls) n.className = cls;
  if (txt !== undefined) n.textContent = txt;
  return n;
};
const toast = (msg, kind = "") => {
  const t = $("#toast");
  t.className = "toast" + (kind ? (" " + kind) : "");
  t.textContent = msg;
  t.style.display = "block";
  setTimeout(() => t.style.display = "none", 3000);
};

const pendingGroupToggleIds = new Set();

let outputPins = [];
let pwmChannels = [];
const state = {
  wifi: { enabled: true, mode: "ap", ap: { ssid: "" }, sta: { ssid: "" } },
  patterns: [],
  groups: [],
  lights: []
};
let savedLogic = "";
function showDirty() {
  $("#dirty").hidden = !savedLogic || JSON.stringify(collectConfigOnly()) === savedLogic;
}
window.addEventListener("beforeunload", e => {
  if (!$("#dirty").hidden) { e.preventDefault(); e.returnValue = ""; }
});

const restoreState = {
  kind: "",
  title: "",
  warnings: []
};

const modalState = {
  kind: null,
  mode: "create",
  index: -1
};

function nextPatternId() {
  return state.patterns.reduce((n, p) => Math.max(n, p.id + 1), 0);
}

function removePattern(index) {
  if (state.lights.some(l => l.patternIndex === index)) {
    toast("Bitte zuerst alle Ausgänge dieses Patterns neu zuordnen", "err");
    return false;
  }
  state.patterns.splice(index, 1);
  for (const light of state.lights) if (light.patternIndex > index) --light.patternIndex;
  return true;
}

function clonePattern(pattern = {}) {
  return {
    id: pattern.id,
    name: pattern.name || "",
    steps: Array.isArray(pattern.steps) ? pattern.steps.map(step => ({
      duration_ms: Number(step.duration_ms || 0),
      level: Number(step.level || 0),
      fade: !!step.fade
    })) : []
  };
}

function cloneGroup(group = {}) {
  return {
    id: Number(group.id || 0),
    name: group.name || "",
    enabled: String(group.enabled) !== "false",
    inverted: normalizeBoolean(group.inverted, false)
  };
}

function cloneLight(light = {}) {
  return {
    pin: Number(light.pin || 0),
    channel: Number(light.channel || 0),
    patternIndex: Number(light.patternIndex || 0),
    extraPauseMs: Number(light.extraPauseMs ?? light.restOverrideMs ?? -1),
    groupId: Number(light.groupId || 0),
    phase_ms: Number(light.phase_ms || 0)
  };
}

function getNextGroupId() {
  if (!Array.isArray(state.groups) || state.groups.length === 0) return 0;
  return state.groups.reduce((maxId, g) => Math.max(maxId, Number(g.id) || 0), -1) + 1;
}

function confirmDelete(label) {
  return window.confirm(`Soll ${label} wirklich gelöscht werden?`);
}

function patternDurationMs(steps, extraPauseMs = 0) {
  // Wie PatternClock::reset verlängert nur die Zusatzpause den letzten Schritt.
  return steps.reduce((total, step, index) => {
    const pause = index === steps.length - 1 ? Math.max(0, extraPauseMs) : 0;
    return total + Math.min(65535, Math.max(0, Number(step.duration_ms || 0)) + pause);
  }, 0);
}

function cycleSummary(pattern, extraPauseMs = 0) {
  if (!pattern) return "Kein Pattern ausgewählt";
  const base = patternDurationMs(pattern.steps);
  const total = patternDurationMs(pattern.steps, extraPauseMs);
  if (!total) return "Gesamtdauer 0 ms · kein zeitlicher Wechsel";
  const detail = extraPauseMs > 0
    ? ` (${base} ms Pattern + ${total - base} ms Zusatzpause${total - base < extraPauseMs ? ", begrenzt" : ""})`
    : " inkl. Pausen";
  return `Gesamtdauer ${total} ms${detail}`;
}

function patternSummary(pattern) {
  const steps = Array.isArray(pattern.steps) ? pattern.steps : [];
  if (!steps.length) return "Noch keine Schritte";
  return `${steps.length} ${steps.length === 1 ? "Schritt" : "Schritte"} · ${cycleSummary(pattern)}`;
}

function formatOutputCount(count) {
  return `${count} ${count === 1 ? "Ausgang" : "Ausgänge"}`;
}

function getConfigSnapshot() {
  const wifi = collectWifiOnly();
  delete wifi.ap.password;
  delete wifi.sta.password;
  return { wifi, ...collectConfigOnly() };
}

function sanitizeFilenamePart(value) {
  return String(value || "")
    .toLowerCase()
    .replace(/[^a-z0-9_-]+/g, "-")
    .replace(/^-+|-+$/g, "") || "backup";
}

function normalizeBoolean(value, fallback = true) {
  if (typeof value === "boolean") return value;
  if (typeof value === "number") return value !== 0;
  if (typeof value === "string") {
    const normalized = value.trim().toLowerCase();
    if (["true", "1", "yes", "ja", "on"].includes(normalized)) return true;
    if (["false", "0", "no", "nein", "off"].includes(normalized)) return false;
  }
  return fallback;
}

function normalizeInteger(value, fallback = 0) {
  const num = Number(value);
  return Number.isFinite(num) ? Math.trunc(num) : fallback;
}

function pushUnknownKeys(value, allowedKeys, path, warnings) {
  if (!value || typeof value !== "object" || Array.isArray(value)) return;
  Object.keys(value).forEach(key => {
    if (!allowedKeys.includes(key)) warnings.push(`${path}.${key} wird von dieser Firmware nicht verwendet`);
  });
}

function renderRestoreReport() {
  const report = $("#restore-report");
  if (!restoreState.title && !restoreState.warnings.length) {
    report.style.display = "none";
    report.className = "note";
    report.innerHTML = "";
    return;
  }

  report.style.display = "";
  report.className = `notice-card ${restoreState.kind || ""}`.trim();
  const items = restoreState.warnings.map(warning => `<li>${escapeHtml(warning)}</li>`).join("");
  report.innerHTML = `<strong>${escapeHtml(restoreState.title)}</strong>${items ? `<ul>${items}</ul>` : ""}`;
}

function setRestoreReport(kind, title, warnings = []) {
  restoreState.kind = kind;
  restoreState.title = title;
  restoreState.warnings = warnings.slice();
  renderRestoreReport();
}

function clearRestoreReport() {
  setRestoreReport("", "", []);
}

function normalizeImportedConfig(rawData) {
  const warnings = [];
  const current = getConfigSnapshot();

  if (!rawData || typeof rawData !== "object" || Array.isArray(rawData)) {
    throw new Error("Backup enthält kein gültiges JSON-Objekt");
  }

  let configSource = rawData;
  if (rawData.config && typeof rawData.config === "object" && !Array.isArray(rawData.config)) {
    pushUnknownKeys(rawData, ["backup_format", "backup_version", "created_at", "source", "config"], "backup", warnings);
    configSource = rawData.config;
  }

  pushUnknownKeys(configSource, ["version", "wifi", "patterns", "groups", "lights"], "config", warnings);

  const normalized = {
    wifi: current.wifi,
    patterns: current.patterns,
    groups: current.groups,
    lights: current.lights
  };

  if ("wifi" in configSource) {
    if (configSource.wifi && typeof configSource.wifi === "object" && !Array.isArray(configSource.wifi)) {
      const wifi = configSource.wifi;
      pushUnknownKeys(wifi, ["enabled", "mode", "ap", "sta"], "config.wifi", warnings);
      if (wifi.ap && typeof wifi.ap === "object" && !Array.isArray(wifi.ap)) {
        pushUnknownKeys(wifi.ap, ["ssid", "password", "hasPassword"], "config.wifi.ap", warnings);
      } else if ("ap" in wifi && wifi.ap != null) {
        warnings.push("config.wifi.ap ist ungültig und wurde ignoriert");
      }
      if (wifi.sta && typeof wifi.sta === "object" && !Array.isArray(wifi.sta)) {
        pushUnknownKeys(wifi.sta, ["ssid", "password", "hasPassword"], "config.wifi.sta", warnings);
      } else if ("sta" in wifi && wifi.sta != null) {
        warnings.push("config.wifi.sta ist ungültig und wurde ignoriert");
      }

      const mode = String(wifi.mode || current.wifi.mode || "ap").toLowerCase();
      normalized.wifi = {
        enabled: normalizeBoolean(wifi.enabled, current.wifi.enabled),
        mode: (mode === "ap" || mode === "sta") ? mode : current.wifi.mode
      };
      if (mode !== "ap" && mode !== "sta" && "mode" in wifi) {
        warnings.push(`config.wifi.mode="${wifi.mode}" ist unbekannt; bestehender Wert bleibt erhalten`);
      }
      normalized.wifi.ap = {
        ssid: typeof wifi.ap?.ssid === "string" ? wifi.ap.ssid : current.wifi.ap?.ssid || "",
        ...(typeof wifi.ap?.password === "string" ? { password: wifi.ap.password } : {})
      };
      normalized.wifi.sta = {
        ssid: typeof wifi.sta?.ssid === "string" ? wifi.sta.ssid : current.wifi.sta?.ssid || "",
        ...(typeof wifi.sta?.password === "string" ? { password: wifi.sta.password } : {})
      };
    } else {
      warnings.push("config.wifi ist ungültig; bestehende WLAN-Konfiguration bleibt erhalten");
    }
  } else {
    warnings.push("config.wifi fehlt; bestehende WLAN-Konfiguration bleibt erhalten");
  }

  if ("patterns" in configSource) {
    if (Array.isArray(configSource.patterns)) {
      normalized.patterns = configSource.patterns.flatMap((pattern, patternIndex) => {
        if (!pattern || typeof pattern !== "object" || Array.isArray(pattern)) {
          warnings.push(`config.patterns[${patternIndex}] ist ungültig und wurde übersprungen`);
          return [];
        }
        pushUnknownKeys(pattern, ["id", "name", "steps"], `config.patterns[${patternIndex}]`, warnings);
        let steps = [];
        if (Array.isArray(pattern.steps)) {
          steps = pattern.steps.flatMap((step, stepIndex) => {
            if (!step || typeof step !== "object" || Array.isArray(step)) {
              warnings.push(`config.patterns[${patternIndex}].steps[${stepIndex}] ist ungültig und wurde übersprungen`);
              return [];
            }
            pushUnknownKeys(step, ["duration_ms", "level", "fade"], `config.patterns[${patternIndex}].steps[${stepIndex}]`, warnings);
            const duration = normalizeInteger(step.duration_ms, 0);
            const level = Math.max(0, Math.min(255, normalizeInteger(step.level, 0)));
            const fade = normalizeBoolean(step.fade, false);
            return [{ duration_ms: Math.max(0, duration), level, fade }];
          });
        } else if ("steps" in pattern) {
          warnings.push(`config.patterns[${patternIndex}].steps ist ungültig; Pattern wird ohne Schritte übernommen`);
        }
        return [{
          id: pattern.id ?? patternIndex,
          name: typeof pattern.name === "string" ? pattern.name : "",
          steps
        }];
      });
    } else {
      warnings.push("config.patterns ist ungültig; bestehende Pattern bleiben erhalten");
    }
  } else {
    warnings.push("config.patterns fehlt; bestehende Pattern bleiben erhalten");
  }

  if ("groups" in configSource) {
    if (Array.isArray(configSource.groups)) {
      const seenIds = new Set();
      normalized.groups = configSource.groups.flatMap((group, groupIndex) => {
        if (!group || typeof group !== "object" || Array.isArray(group)) {
          warnings.push(`config.groups[${groupIndex}] ist ungültig und wurde übersprungen`);
          return [];
        }
        pushUnknownKeys(group, ["id", "name", "enabled", "inverted"], `config.groups[${groupIndex}]`, warnings);
        const parsedId = Number(group.id);
        if (!Number.isFinite(parsedId)) {
          warnings.push(`config.groups[${groupIndex}].id ist ungültig und wurde übersprungen`);
          return [];
        }
        const id = Math.trunc(parsedId);
        if (seenIds.has(id)) {
          warnings.push(`config.groups[${groupIndex}] verwendet die doppelte ID ${id} und wurde übersprungen`);
          return [];
        }
        seenIds.add(id);
        return [{
          id,
          name: typeof group.name === "string" ? group.name : "",
          enabled: normalizeBoolean(group.enabled, true),
          inverted: normalizeBoolean(group.inverted, false)
        }];
      });
    } else {
      warnings.push("config.groups ist ungültig; bestehende Gruppen bleiben erhalten");
    }
  } else {
    warnings.push("config.groups fehlt; bestehende Gruppen bleiben erhalten");
  }

  if ("lights" in configSource) {
    if (Array.isArray(configSource.lights)) {
      const pins = new Set(), channels = new Set();
      normalized.lights = configSource.lights.flatMap((light, lightIndex) => {
        if (!light || typeof light !== "object" || Array.isArray(light)) {
          warnings.push(`config.lights[${lightIndex}] ist ungültig und wurde übersprungen`);
          return [];
        }
        pushUnknownKeys(light, ["pin", "channel", "patternId", "patternIndex", "extraPauseMs", "restOverrideMs", "groupId", "phase_ms"], `config.lights[${lightIndex}]`, warnings);
        if (!outputPins.includes(light.pin) || pins.has(light.pin)) {
          throw new Error(`Ausgang #${lightIndex}: GPIO ${light.pin} ist ungültig oder belegt`);
        }
        if (!pwmChannels.includes(light.channel) || channels.has(light.channel)) {
          throw new Error(`Ausgang #${lightIndex}: LEDC-Kanal ${light.channel} ist ungültig oder belegt`);
        }
        pins.add(light.pin);
        channels.add(light.channel);
        return [{
          pin: light.pin,
          channel: light.channel,
          patternIndex: light.patternId == null ? normalizeInteger(light.patternIndex, 0)
            : normalized.patterns.findIndex(pattern => pattern.id === light.patternId),
          extraPauseMs: normalizeInteger(light.extraPauseMs ?? light.restOverrideMs, -1),
          groupId: normalizeInteger(light.groupId, 0),
          phase_ms: Math.max(0, normalizeInteger(light.phase_ms, 0))
        }];
      });
    } else {
      warnings.push("config.lights ist ungültig; bestehende Ausgänge bleiben erhalten");
    }
  } else {
    warnings.push("config.lights fehlt; bestehende Ausgänge bleiben erhalten");
  }

  if (normalized.patterns.length === 0) {
    warnings.push("Die importierte Konfiguration enthält keine gültigen Pattern");
  }

  if (normalized.groups.length === 0) {
    warnings.push("Die importierte Konfiguration enthält keine gültigen Gruppen");
  }

  const ids = new Set();
  for (const pattern of normalized.patterns) {
    if (!Number.isInteger(pattern.id) || pattern.id < 0 || pattern.id >= 2147483647 || ids.has(pattern.id))
      throw new Error("Ungültige oder doppelte Pattern-ID");
    ids.add(pattern.id);
  }
  for (const light of normalized.lights) {
    if (!normalized.patterns[light.patternIndex]) throw new Error(`GPIO ${light.pin}: Pattern fehlt`);
    if (!normalized.groups.some(g => g.id === light.groupId)) throw new Error(`GPIO ${light.pin}: Gruppe fehlt`);
  }

  return { config: normalized, warnings };
}

function applyConfigToState(config) {
  state.wifi = config.wifi;
  state.patterns = config.patterns.map(clonePattern);
  state.groups = config.groups.map(cloneGroup);
  state.lights = config.lights.map(cloneLight);
  renderWifi();
  renderPatterns();
  renderGroups();
  renderLights();
}

function buildBackupPayload() {
  return {
    backup_format: "blaulicht-config-backup",
    backup_version: 2,
    created_at: new Date().toISOString(),
    source: {
      host: location.host || location.hostname || "device",
      gui_path: location.pathname || "/"
    },
    config: getConfigSnapshot()
  };
}

function describeGroupLights(groupId) {
  const assigned = state.lights
    .map((light, idx) => ({ light, idx }))
    .filter(entry => Number(entry.light.groupId) === Number(groupId));
  if (!assigned.length) return "Keine Ausgänge zugeordnet";
  return assigned
    .map(({ light, idx }) => `#${idx} GPIO ${light.pin}`)
    .join(", ");
}

function getGroupLights(groupId) {
  return state.lights
    .map((light, idx) => ({ light, idx }))
    .filter(entry => Number(entry.light.groupId) === Number(groupId));
}

function getGroupLabel(groupId) {
  const group = state.groups.find(entry => Number(entry.id) === Number(groupId));
  if (!group) return `Gruppe ${groupId}`;
  return group.name ? `Gruppe ${groupId} (${group.name})` : `Gruppe ${groupId}`;
}

function getGroupAccent(groupId) {
  const numericId = Number(groupId) || 0;
  const hue = ((numericId * 73) % 360 + 360) % 360;
  return {
    border: `hsla(${hue}, 70%, 55%, 0.92)`,
    bgSoft: `hsla(${hue}, 80%, 55%, 0.12)`,
    bgStrong: `hsla(${hue}, 85%, 55%, 0.2)`,
    text: `hsl(${hue}, 90%, 84%)`
  };
}

async function persistGroupToggle(groupIndex, nextEnabled) {
  const group = state.groups[groupIndex];
  if (!group) return;

  const previousEnabled = !!group.enabled;
  const groupKey = Number(group.id);
  group.enabled = !!nextEnabled;
  pendingGroupToggleIds.add(groupKey);
  renderGroups();

  try {
    const response = await fetch("/api/group", {
      method: "PUT", headers: { "Content-Type": "application/json" },
      body: JSON.stringify({id: group.id, enabled: group.enabled})
    });
    if (!response.ok) throw new Error("Gruppe zuerst speichern");
    const saved = JSON.parse(savedLogic);
    const stored = saved.groups.find(entry => entry.id === group.id);
    if (stored) stored.enabled = group.enabled;
    savedLogic = JSON.stringify(saved);
    toast(`Gruppe ${group.name || group.id} ${group.enabled ? "aktiviert" : "deaktiviert"}`, "ok");
  } catch (_) {
    group.enabled = previousEnabled;
    toast(`Gruppe ${group.name || group.id} konnte nicht umgeschaltet werden`, "err");
  } finally {
    pendingGroupToggleIds.delete(groupKey);
    renderGroups();
  }
}

function getReconnectTarget() {
  if (state.wifi.mode === "sta" && String(state.wifi.enabled) !== "false") {
    return {
      modeLabel: "Clientmodus",
      targetUrl: "http://blaulicht.local",
      helperText: "Nach dem Wechsel in den WLAN-Clientmodus wird der ESP32 im Zielnetz unter diesem Hostnamen gesucht."
    };
  }

  return {
    modeLabel: "Access-Point-Modus",
    targetUrl: "http://192.168.4.1",
    helperText: "Nach dem Neustart des WLANs wird wieder der lokale Access Point des ESP32 aufgerufen."
  };
}

function escapeXml(value) {
  return String(value)
    .replace(/&/g, "&amp;")
    .replace(/</g, "&lt;")
    .replace(/>/g, "&gt;")
    .replace(/"/g, "&quot;")
    .replace(/'/g, "&apos;");
}

function escapeHtml(value) {
  return escapeXml(value).replace(/&apos;/g, "&#39;");
}

function downloadText(filename, content, type) {
  const blob = new Blob([content], { type });
  const url = URL.createObjectURL(blob);
  const a = document.createElement("a");
  a.href = url;
  a.download = filename;
  document.body.appendChild(a);
  a.click();
  a.remove();
  URL.revokeObjectURL(url);
}

function openReconnectWindow() {
  const reconnect = getReconnectTarget();
  const targetUrl = reconnect.targetUrl;
  const popup = window.open("", "_blank");
  if (!popup) {
    toast(`Popup blockiert. Bitte nach dem WLAN-Wechsel manuell ${targetUrl} öffnen.`, "warn");
    return;
  }

  const html = `<!doctype html>
<html lang="de">
<head>
  <meta charset="utf-8" />
  <meta name="viewport" content="width=device-width,initial-scale=1" />
  <title>ESP32 neu verbinden</title>
  <style>
:root {
  --bg: #0f1115;
  --panel: #171a21;
  --txt: #e7eef7;
  --muted: #8ea0b5;
  --acc: #3aa3ff;
}
body {
  margin: 0;
  min-height: 100vh;
  display: grid;
  place-items: center;
  background: radial-gradient(circle at top, #20334f, #0f1115 60%);
  color: var(--txt);
  font-family: system-ui, -apple-system, Segoe UI, Roboto, sans-serif;
  padding: 24px;
  box-sizing: border-box;
}
.card {
  width: min(560px, 100%);
  background: var(--panel);
  border: 1px solid #28405e;
  border-radius: 18px;
  padding: 24px;
  box-shadow: 0 24px 60px rgba(0,0,0,.35);
}
h1 { margin: 0 0 10px; font-size: 1.5rem; }
p { color: var(--muted); line-height: 1.5; }
.count {
  margin: 18px 0;
  font-size: 3rem;
  font-weight: 700;
  color: var(--acc);
}
code, a {
  color: var(--txt);
  word-break: break-all;
}
a {
  display: inline-block;
  margin-top: 8px;
}
  </style>
</head>
<body>
  <div class="card">
<h1>ESP32 verbindet sich neu</h1>
<p>Dieses Fenster wartet, bis die WLAN-Umstellung abgeschlossen ist. Danach wird automatisch das passende Ziel für den ${reconnect.modeLabel} aufgerufen.</p>
<div class="count" id="count">30</div>
<p>${reconnect.helperText}</p>
<p>Zieladresse: <code>${targetUrl}</code></p>
<a id="manual-link" href="${targetUrl}">${targetUrl}</a>
  </div>
  <script>
let remaining = 30;
const count = document.getElementById('count');
const timer = setInterval(() => {
  remaining -= 1;
  count.textContent = String(remaining);
  if (remaining <= 0) {
    clearInterval(timer);
    window.location.href = ${JSON.stringify(targetUrl)};
  }
}, 1000);
  <\/script>
</body>
</html>`;
  popup.document.open();
  popup.document.write(html);
  popup.document.close();
}

function exportPatternsXml() {
  const lines = ['<?xml version="1.0" encoding="UTF-8"?>', "<patterns>"];
  state.patterns.forEach(pattern => {
    lines.push(`  <pattern name="${escapeXml(pattern.name || "")}">`);
    (pattern.steps || []).forEach(step => {
      lines.push(
        `    <step duration_ms="${Number(step.duration_ms || 0)}" level="${Number(step.level || 0)}" fade="${step.fade ? "true" : "false"}" />`
      );
    });
    lines.push("  </pattern>");
  });
  lines.push("</patterns>");
  downloadText("patterns.xml", lines.join("\n"), "application/xml;charset=utf-8");
  toast("Patterns als XML heruntergeladen", "ok");
}

function downloadConfigBackup() {
  const payload = buildBackupPayload();
  const timestamp = new Date().toISOString().replace(/[:.]/g, "-");
  const hostPart = sanitizeFilenamePart(location.hostname || "device");
  downloadText(`blaulicht-config-${hostPart}-${timestamp}.json`, JSON.stringify(payload, null, 2), "application/json;charset=utf-8");
  setRestoreReport("ok", "Backup heruntergeladen", [
    "Die Datei enthält WLAN-Namen, Pattern, Gruppen und Ausgänge. Passwörter sind ausgenommen.",
    "Beim späteren Restore werden unbekannte oder ungültige Felder als Warnung angezeigt."
  ]);
  toast("Backup heruntergeladen", "ok");
}

function parsePatternsXml(text) {
  const parser = new DOMParser();
  const xml = parser.parseFromString(text, "application/xml");
  if (xml.querySelector("parsererror")) throw new Error("XML konnte nicht gelesen werden");
  const patternNodes = Array.from(xml.querySelectorAll("patterns > pattern"));
  if (!patternNodes.length) throw new Error("Keine <pattern>-Einträge gefunden");

  return patternNodes.map(node => ({
    name: node.getAttribute("name") || "Pattern",
    steps: Array.from(node.querySelectorAll(":scope > step")).map(stepNode => ({
      duration_ms: Number(stepNode.getAttribute("duration_ms") || 0),
      level: Number(stepNode.getAttribute("level") || 0),
      fade: String(stepNode.getAttribute("fade") || "false") === "true"
    }))
  }));
}

function fillSelectOptions(select, options, selectedValue) {
  select.innerHTML = "";
  options.forEach(option => {
    const o = el("option", "", option.label);
    o.value = String(option.value);
    select.appendChild(o);
  });
  select.value = String(selectedValue);
}

function setModalContent({ title, subtitle, content, onSave }) {
  $("#entity-modal-title").textContent = title;
  $("#entity-modal-subtitle").textContent = subtitle;
  const body = $("#entity-modal-body");
  body.innerHTML = "";
  body.appendChild(content);
  $("#entity-modal-save").onclick = async () => {
    const ok = await onSave();
    if (ok !== false) closeEntityModal();
  };
  $("#entity-modal-backdrop").classList.add("open");
  const firstField = body.querySelector("input, select, textarea, button");
  if (firstField) firstField.focus();
}

function closeEntityModal() {
  modalState.kind = null;
  modalState.mode = "create";
  modalState.index = -1;
  $("#entity-modal-backdrop").classList.remove("open");
  $("#entity-modal-body").innerHTML = "";
  $("#entity-modal-save").onclick = null;
}

function createField(label, input) {
  const wrap = el("div");
  const l = el("label", "", label);
  wrap.append(l, input);
  return wrap;
}

function createStepEditorRow(step, onDelete, move, index, count) {
  const row = el("div", "tbl-row tbl-steps");
  const dur = el("input"); dur.type = "number"; dur.min = 0; dur.max = 65535; dur.value = Number(step.duration_ms || 0);
  const level = el("input"); level.type = "number"; level.min = 0; level.max = 255; level.value = Number(step.level || 0);
  const fade = el("select");
  fade.innerHTML = '<option value="false">false</option><option value="true">true</option>';
  fade.value = String(!!step.fade);
  const remove = el("button", "btn btn-err", "✖");

  dur.addEventListener("input", () => step.duration_ms = Number(dur.value || 0));
  level.addEventListener("input", () => step.level = Number(level.value || 0));
  fade.addEventListener("change", () => step.fade = (fade.value === "true"));
  remove.addEventListener("click", onDelete);
  remove.setAttribute("aria-label", "Schritt entfernen");
  const actions = el("div", "step-actions");
  for (const delta of [-1, 1]) {
    const btn = el("button", "btn", delta < 0 ? "↑" : "↓");
    btn.setAttribute("aria-label", delta < 0 ? "Schritt nach oben" : "Schritt nach unten");
    btn.disabled = index + delta < 0 || index + delta >= count;
    btn.onclick = () => move(index + delta);
    actions.append(btn);
  }
  actions.append(remove);
  row.draggable = true;
  row.ondragstart = event => event.dataTransfer.setData("application/x-blink-step", String(index));
  row.ondragover = event => event.preventDefault();
  row.ondrop = event => {
    event.preventDefault();
    const from = event.dataTransfer.getData("application/x-blink-step");
    if (from !== "" && Number(from) < count) move(index, Number(from));
  };

  row.append(
    createCell(dur, "Dauer (ms)"),
    createCell(level, "Level (0-255)"),
    createCell(fade, "Fade"),
    createCell(actions, "Aktion", "action-cell")
  );
  return row;
}

function createCell(child, label = "", extraClass = "") {
  const c = el("div", "tbl-cell" + (extraClass ? (" " + extraClass) : ""));
  if (label) c.dataset.label = label;
  c.appendChild(child);
  return c;
}

function patternPreview(steps) {
  const canvas = el("canvas");
  canvas.width = 800;
  canvas.height = 104;
  canvas.style.cssText = "width:100%;height:64px;background:#0e1116;border-radius:8px;margin:6px 0";
  const total = patternDurationMs(steps);
  canvas.setAttribute("aria-label", "Helligkeitsverlauf über " + total + " ms");
  canvas.setAttribute("role", "img");
  const ctx = canvas.getContext("2d");
  ctx.lineWidth = 2;
  ctx.strokeStyle = "#293643";
  ctx.beginPath();
  for (let x = 0; x <= 800; x += 100) { ctx.moveTo(x, 0); ctx.lineTo(x, 104); }
  ctx.stroke();
  if (!steps.length) return canvas;
  const y = level => 98 - level * 92 / 255;
  const last = y(steps[steps.length - 1].level);
  let x = 0;
  ctx.beginPath();
  ctx.moveTo(0, last);
  if (!total) ctx.lineTo(800, last);
  else for (const step of steps) {
    if (!step.fade) ctx.lineTo(x, y(step.level));
    x += 800 * Math.max(0, step.duration_ms) / total;
    ctx.lineTo(x, y(step.level));
  }
  ctx.strokeStyle = "#57c4ff";
  ctx.lineWidth = 4;
  ctx.stroke();
  return canvas;
}

function openPatternModal(index = -1) {
  modalState.kind = "pattern";
  modalState.mode = index >= 0 ? "edit" : "create";
  modalState.index = index;

  const working = clonePattern(index >= 0 ? state.patterns[index] : { id: nextPatternId(), name: "", steps: [] });
  if (!working.steps.length) {
    working.steps.push({ duration_ms: 100, level: 255, fade: false });
  }

  const content = el("div", "grid");
  const nameInput = el("input");
  nameInput.placeholder = "Pattern-Name";
  nameInput.value = working.name;
  nameInput.addEventListener("input", () => working.name = nameInput.value);
  content.appendChild(createField("Name", nameInput));

  const stepsWrap = el("div");
  const stepsHead = el("div", "row section-header");
  stepsHead.appendChild(el("h4", "", "Schritte"));
  const addStep = el("button", "btn btn-acc", "＋ Schritt");
  stepsHead.appendChild(addStep);
  stepsWrap.appendChild(stepsHead);
  const chart = el("div");
  const duration = el("output", "hl");
  stepsWrap.append(duration, chart);
  const refreshChart = () => {
    duration.textContent = cycleSummary(working);
    chart.replaceChildren(patternPreview(working.steps));
  };

  const table = el("div", "tbl");
  const head = el("div", "tbl-head tbl-steps");
  head.append(
    el("div", "tbl-cell", "Dauer (ms)"),
    el("div", "tbl-cell", "Level (0-255)"),
    el("div", "tbl-cell", "Fade"),
    el("div", "tbl-cell", "Aktion")
  );
  table.appendChild(head);

  table.addEventListener("input", refreshChart);
  table.addEventListener("change", refreshChart);
  function renderSteps() {
    refreshChart();
    Array.from(table.querySelectorAll(".tbl-row")).forEach(row => row.remove());
    working.steps.forEach((step, sidx) => {
      table.appendChild(createStepEditorRow(step, () => {
        working.steps.splice(sidx, 1);
        if (!working.steps.length) {
          working.steps.push({ duration_ms: 100, level: 0, fade: false });
        }
        renderSteps();
      }, (to, from = sidx) => {
        const [moved] = working.steps.splice(from, 1);
        working.steps.splice(to, 0, moved);
        renderSteps();
      }, sidx, working.steps.length));
    });
  }

  addStep.addEventListener("click", () => {
    working.steps.push({ duration_ms: 100, level: 0, fade: false });
    renderSteps();
  });

  renderSteps();
  stepsWrap.appendChild(table);
  content.appendChild(stepsWrap);

  setModalContent({
    title: index >= 0 ? `Pattern ${index} bearbeiten` : "Neues Pattern",
    subtitle: "Pattern-Daten und Schritte getrennt von der Listenansicht bearbeiten.",
    content,
    onSave: () => {
      working.name = working.name.trim() || `Pattern ${index >= 0 ? index : state.patterns.length}`;
      if (working.steps.some(step => !Number.isInteger(step.duration_ms) || step.duration_ms < 0 ||
          step.duration_ms > 65535 || !Number.isInteger(step.level) || step.level < 0 || step.level > 255)) {
        toast("Dauer 0–65535 ms und Helligkeit 0–255 als ganze Zahlen eingeben", "err");
        return false;
      }
      working.steps = working.steps.map(step => ({
        duration_ms: Number(step.duration_ms || 0),
        level: Math.max(0, Math.min(255, Number(step.level || 0))),
        fade: !!step.fade
      }));

      if (index >= 0) state.patterns[index] = working;
      else state.patterns.push(working);
      renderPatterns();
      renderLights();
      toast(index >= 0 ? "Pattern aktualisiert" : "Pattern angelegt", "ok");
    }
  });
}

function openGroupModal(index = -1) {
  modalState.kind = "group";
  modalState.mode = index >= 0 ? "edit" : "create";
  modalState.index = index;

  const working = cloneGroup(index >= 0 ? state.groups[index] : { id: getNextGroupId(), name: "", enabled: true });
  const content = el("div", "grid cols-2");

  const idInput = el("input");
  idInput.type = "number";
  idInput.disabled = index >= 0 && getGroupLights(working.id).length > 0;
  idInput.value = working.id;
  idInput.addEventListener("input", () => working.id = Number(idInput.value || 0));

  const nameInput = el("input");
  nameInput.value = working.name;
  nameInput.placeholder = "Gruppenname";
  nameInput.addEventListener("input", () => working.name = nameInput.value);

  const enabledSelect = el("select");
  enabledSelect.innerHTML = '<option value="true">Ja</option><option value="false">Nein</option>';
  enabledSelect.value = String(!!working.enabled);
  enabledSelect.addEventListener("change", () => working.enabled = enabledSelect.value === "true");

  const invertedSelect = el("select");
  invertedSelect.innerHTML = '<option value="false">Nein · Active High</option><option value="true">Ja · Active Low</option>';
  invertedSelect.value = String(working.inverted);
  invertedSelect.addEventListener("change", () => working.inverted = invertedSelect.value === "true");

  content.append(
    createField("ID", idInput),
    createField("Name", nameInput),
    createField("Aktiv", enabledSelect),
    createField("Invertiert", invertedSelect)
  );

  setModalContent({
    title: index >= 0 ? `Gruppe ${working.id} bearbeiten` : "Neue Gruppe",
    subtitle: "Bei gemeinsamem Pluspol Active Low wählen. Aus bedeutet dann HIGH, volle Helligkeit LOW.",
    content,
    onSave: () => {
      const duplicate = state.groups.some((group, gidx) => gidx !== index && Number(group.id) === Number(working.id));
      if (duplicate) {
        toast("Diese Gruppen-ID existiert bereits", "err");
        return false;
      }
      working.name = working.name.trim() || `Gruppe ${working.id}`;
      if (index >= 0) {
        for (const light of state.lights) if (light.groupId === state.groups[index].id) light.groupId = working.id;
        state.groups[index] = working;
      }
      else state.groups.push(working);
      renderGroups();
      renderLights();
      toast(index >= 0 ? "Gruppe aktualisiert" : "Gruppe angelegt", "ok");
    }
  });
}

function openLightModal(index = -1) {
  modalState.kind = "light";
  modalState.mode = index >= 0 ? "edit" : "create";
  modalState.index = index;

  if (!state.patterns.length || !state.groups.length) {
    toast("Zuerst mindestens ein Pattern und eine Gruppe anlegen", "err"); return;
  }
  const others = state.lights.filter((_, i) => i !== index);
  const freePins = outputPins.filter(pin => !others.some(l => l.pin === pin));
  const freeChannels = pwmChannels.filter(ch => !others.some(l => l.channel === ch));
  if (!freePins.length || !freeChannels.length) {
    toast("Kein freier GPIO oder LEDC-Kanal verfügbar", "err");
    return;
  }
  const working = cloneLight(index >= 0 ? state.lights[index] : {
    pin: -1,
    channel: freeChannels[0],
    patternIndex: 0,
    extraPauseMs: -1,
    groupId: state.groups[0]?.id ?? 0,
    phase_ms: 0
  });

  const content = el("div", "grid cols-2");
  const pinInput = el("select");
  fillSelectOptions(pinInput, [
    { value: "", label: "GPIO auswählen" },
    ...freePins.map(pin => ({ value: pin, label: `GPIO ${pin}` }))
  ], freePins.includes(working.pin) ? working.pin : "");
  pinInput.options[0].disabled = true;
  const chInput = el("select");
  fillSelectOptions(chInput, freeChannels.map(value => ({ value, label: String(value) })),
    freeChannels.includes(working.channel) ? working.channel : freeChannels[0]);
  const patternSelect = el("select");
  fillSelectOptions(patternSelect, state.patterns.map((pattern, idx) => ({
    value: idx, label: `[${idx}] ${pattern.name || "(ohne Namen)"}`
  })), working.patternIndex);
  const extraPauseInput = el("input"); extraPauseInput.type = "number"; extraPauseInput.value = working.extraPauseMs;
  const groupInput = el("select");
  fillSelectOptions(groupInput, state.groups.map(group => ({
    value: group.id, label: getGroupLabel(group.id)
  })), working.groupId);
  const phaseInput = el("input"); phaseInput.type = "number"; phaseInput.value = working.phase_ms;

  const duration = el("output", "hl");
  duration.style.gridColumn = "1 / -1";
  const refreshDuration = () => {
    duration.textContent = cycleSummary(state.patterns[working.patternIndex], working.extraPauseMs);
  };
  patternSelect.addEventListener("change", () => {
    working.patternIndex = Number(patternSelect.value || 0);
    refreshDuration();
  });
  extraPauseInput.addEventListener("input", () => {
    working.extraPauseMs = Number(extraPauseInput.value || -1);
    refreshDuration();
  });
  refreshDuration();
  groupInput.addEventListener("change", () => working.groupId = Number(groupInput.value || 0));
  phaseInput.addEventListener("input", () => working.phase_ms = Number(phaseInput.value || 0));

  content.append(
    createField("GPIO", pinInput),
    createField("LEDC-Kanal", chInput),
    createField("Pattern", patternSelect),
    createField("Zusatzpause ms (-1=aus)", extraPauseInput),
    duration,
    createField("Gruppe", groupInput),
    createField("Phase ms", phaseInput)
  );

  setModalContent({
    title: index >= 0 ? `Ausgang ${index} bearbeiten` : "Neuer Ausgang",
    subtitle: "Ausgänge werden separat von der Listenansicht gepflegt.",
    content,
    onSave: () => {
      if (!pinInput.value || !freePins.includes(Number(pinInput.value))) {
        toast("Bitte einen gültigen GPIO auswählen", "err");
        return false;
      }
      working.pin = Number(pinInput.value);
      working.channel = Number(chInput.value);
      if (index >= 0) state.lights[index] = working;
      else state.lights.push(working);
      renderGroups();
      renderLights();
      toast(index >= 0 ? "Ausgang aktualisiert" : "Ausgang angelegt", "ok");
    }
  });
}

async function loadAll() {
  const r = await fetch("/api/config");
  if (!r.ok) { toast("Konnte /api/config nicht laden", "err"); return; }
  const cfg = await r.json();

  state.patterns = (cfg.patterns || []).map(clonePattern);
  state.groups = (cfg.groups || []).map(cloneGroup);
  state.lights = (cfg.lights || []).map(cloneLight);
  state.wifi = cfg.wifi || state.wifi;
  savedLogic = JSON.stringify(collectConfigOnly());

  const sysR = await fetch("/api/sysinfo");
  if (!sysR.ok) throw new Error("Systeminformationen fehlen");
  const sys = await sysR.json();
  outputPins = sys.output_pins || [];
  pwmChannels = Array.from({ length: sys.max_ledc_channels }, (_, i) => i);
  $("#badge-board").textContent = `Board: ${sys.board_name} (${sys.num_lights}/${sys.max_ledc_channels})`;
  $("#badge-mode").textContent = "Modus: " + sys.wifi_runtime.toUpperCase() +
    (Number.isFinite(sys.rssi) ? " · " + sys.rssi + " dBm" : "");
  $("#badge-ip").textContent = "Adresse: " + location.hostname;
  renderWifi();
  renderPatterns();
  renderGroups();
  renderLights();
  renderSysinfo(sys);
}

function renderSysinfo(s) {
  const heapTotalBytes = Number(s.heap_total_bytes || 0);
  const heapFreeBytes = Number(s.heap_free_bytes || 0);
  const heapUsedBytes = Math.max(0, heapTotalBytes - heapFreeBytes);
  const heapKb = Math.round((Number(s.heap_free_bytes || 0) / 1024) * 10) / 10;
  const fsUsedKb = Math.round((Number(s.fs_used_bytes || 0) / 1024) * 10) / 10;
  const fsFreeKb = Math.round((Number(s.fs_free_bytes || 0) / 1024) * 10) / 10;
  const fsTotalKb = Math.round((Number(s.fs_total_bytes || 0) / 1024) * 10) / 10;
  const heapUsedPercent = heapTotalBytes > 0 ? Math.round((heapUsedBytes / heapTotalBytes) * 100) : 0;
  const fsUsedPercent = Number(s.fs_total_bytes || 0) > 0 ? Math.round((Number(s.fs_used_bytes || 0) / Number(s.fs_total_bytes || 1)) * 100) : 0;
  $("#sysinfo").innerHTML = `
    <strong>Board:</strong> ${s.board_name || "?"} <span class="muted">(${s.max_led_outputs || "?"} LED-Ausgänge)</span><br>
    <strong>LEDC:</strong> ${s.ledc_freq_hz} Hz / ${s.ledc_res_bits} Bit, Kanäle: ${s.max_ledc_channels}<br>
    <strong>PWM eingerichtet:</strong> ${s.attached_outputs ?? "–"} von ${s.num_lights} konfigurierten Ausgängen<br>
    <strong>WLAN konfiguriert:</strong> ${state.wifi.mode === "sta" ? "Client" : "Access Point"}
    <div class="stats-grid">
      <div class="stat-card">
        <div class="stat-head">
          <span class="stat-label">Heap-Auslastung</span>
          <span class="stat-value">${heapUsedPercent}% belegt</span>
        </div>
        <div class="meter"><div class="meter-bar" style="width:${heapUsedPercent}%"></div></div>
        <div class="stat-note">${heapKb} KB frei von ${Math.round((heapTotalBytes / 1024) * 10) / 10} KB Heap</div>
      </div>
      <div class="stat-card">
        <div class="stat-head">
          <span class="stat-label">LittleFS-Auslastung</span>
          <span class="stat-value">${fsUsedPercent}% belegt</span>
        </div>
        <div class="meter"><div class="meter-bar" style="width:${fsUsedPercent}%"></div></div>
        <div class="stat-note">${fsUsedKb} KB belegt, ${fsFreeKb} KB frei von ${fsTotalKb} KB</div>
      </div>
    </div>
  `;
}

function renderWifi() {
  $("#ap-clear").checked = $("#sta-clear").checked = false;
  $("#wifi-enabled").value = String(!!state.wifi.enabled);
  $("#wifi-mode").value = state.wifi.mode || "ap";
  $("#ap-ssid").value = state.wifi.ap?.ssid || "";
  $("#ap-pass").value = state.wifi.ap?.password || "";
  $("#sta-ssid").value = state.wifi.sta?.ssid || "";
  $("#sta-pass").value = state.wifi.sta?.password || "";
  $("#sta-hostinfo").style.display = state.wifi.mode === "sta" ? "" : "none";

}

function renderPatterns() {
  showDirty();
  const box = $("#pat-list");
  box.querySelectorAll(".item").forEach(n => n.remove());

  state.patterns.forEach((pattern, idx) => {
    const item = el("div", "item");
    item.appendChild(el("div", "pill", idx));

    const body = el("div", "entity-meta");
    body.appendChild(el("div", "entity-title", pattern.name || `Pattern ${idx}`));
    body.appendChild(el("div", "entity-copy", patternSummary(pattern)));

    body.appendChild(patternPreview(pattern.steps));
    const preview = el("div", "steps-preview");
    (pattern.steps || []).slice(0, 3).forEach(step => {
      const stepEl = el("div", "step");
      stepEl.append(
        el("div", "", `Dauer: ${Number(step.duration_ms || 0)} ms`),
        el("div", "", `Level: ${Number(step.level || 0)}`),
        el("div", "", `Fade: ${step.fade ? "true" : "false"}`)
      );
      preview.appendChild(stepEl);
    });
    if ((pattern.steps || []).length > 3) {
      preview.appendChild(el("div", "note", `+ ${(pattern.steps || []).length - 3} weitere Schritte`));
    }
    body.appendChild(preview);
    item.appendChild(body);

    const actions = el("div", "row item-actions");
    const editBtn = el("button", "btn", "Bearbeiten");
    editBtn.addEventListener("click", () => openPatternModal(idx));
    const delBtn = el("button", "btn btn-err", "Löschen");
    delBtn.addEventListener("click", () => {
      if (!confirmDelete(`Pattern "${pattern.name || idx}"`)) return;
      if (!removePattern(idx)) return;
      renderPatterns();
      renderLights();
    });
    const copy = el("button", "btn", "Duplizieren");
    copy.onclick = () => {
      state.patterns.push({...clonePattern(pattern), id: nextPatternId(), name: pattern.name + " (Kopie)"});
      renderPatterns();
    };
    actions.append(editBtn, copy, delBtn);
    item.appendChild(actions);

    box.appendChild(item);
  });
}

function renderGroups() {
  showDirty();
  const box = $("#grp-list");
  box.querySelectorAll(".item").forEach(n => n.remove());

  state.groups.forEach((group, idx) => {
    const item = el("div", "item");
    const accent = getGroupAccent(group.id);
    const togglePending = pendingGroupToggleIds.has(Number(group.id));
    item.style.borderLeft = `4px solid ${accent.border}`;
    item.style.background = `linear-gradient(90deg, ${accent.bgStrong}, ${accent.bgSoft} 18%, transparent 45%)`;
    item.appendChild(el("div", "pill", group.id));

    const body = el("div", "entity-meta");
    const assignedLights = getGroupLights(group.id);
    body.appendChild(el("div", "entity-title", group.name || `Gruppe ${group.id}`));
    const tags = el("div", "entity-tags");
    const statusChip = el("div", `status-chip${group.enabled ? "" : " off"}`, group.enabled ? "Aktiv" : "Deaktiviert");
    statusChip.style.borderColor = group.enabled ? accent.border : "";
    statusChip.style.background = group.enabled ? accent.bgSoft : "";
    statusChip.style.color = group.enabled ? accent.text : "";
    tags.appendChild(statusChip);
    if (group.inverted) tags.appendChild(el("div", "group-chip", "Active Low"));
    tags.appendChild(el("div", "group-chip", formatOutputCount(assignedLights.length)));
    body.appendChild(tags);
    body.appendChild(el("div", "entity-copy", `Zugeordnet: ${describeGroupLights(group.id)}`));
    const switchRow = el("div", "switch-row");
    const toggle = el("label", "switch");
    toggle.style.cursor = togglePending ? "progress" : "pointer";
    const toggleInput = document.createElement("input");
    toggleInput.type = "checkbox";
    toggleInput.checked = !!group.enabled;
    toggleInput.disabled = togglePending;
    toggleInput.setAttribute("aria-label", `Gruppe ${group.name || group.id} ${group.enabled ? "deaktivieren" : "aktivieren"}`);
    const toggleSlider = el("span", "switch-slider");
    if (togglePending) toggleSlider.style.opacity = ".7";
    toggleInput.addEventListener("change", (event) => {
      event.stopPropagation();
      persistGroupToggle(idx, toggleInput.checked);
    });
    toggle.append(toggleInput, toggleSlider);
    switchRow.appendChild(toggle);
    switchRow.appendChild(el("span", "switch-label", togglePending ? "Wird aktualisiert..." : (group.enabled ? "Aktiv" : "Deaktiviert")));
    body.appendChild(switchRow);
    if (assignedLights.length) {
      const links = el("div", "entity-links");
      assignedLights.forEach(({ light, idx: lightIndex }) => {
        const jumpBtn = el("button", "entity-link", `Ausgang #${lightIndex} (GPIO ${light.pin})`);
        jumpBtn.type = "button";
        jumpBtn.addEventListener("click", () => openLightModal(lightIndex));
        links.appendChild(jumpBtn);
      });
      body.appendChild(links);
    }
    item.appendChild(body);

    const actions = el("div", "row item-actions");
    const editBtn = el("button", "btn", "Bearbeiten");
    editBtn.addEventListener("click", () => openGroupModal(idx));
    const delBtn = el("button", "btn btn-err", "Löschen");
    delBtn.addEventListener("click", () => {
      if (!confirmDelete(`Gruppe "${group.name || group.id}"`)) return;
      if (getGroupLights(group.id).length) {
        toast("Bitte zuerst die Ausgänge dieser Gruppe neu zuordnen", "err"); return;
      }
      state.groups.splice(idx, 1);
      renderGroups();
    });
    actions.append(editBtn, delBtn);
    item.appendChild(actions);

    box.appendChild(item);
  });
}

function renderLights() {
  showDirty();
  const box = $("#light-list");
  box.querySelectorAll(".item").forEach(n => n.remove());

  state.lights.forEach((light, idx) => {
    const item = el("div", "item");
    const accent = getGroupAccent(light.groupId);
    item.style.borderLeft = `4px solid ${accent.border}`;
    item.style.background = `linear-gradient(90deg, ${accent.bgStrong}, ${accent.bgSoft} 18%, transparent 45%)`;
    item.appendChild(el("div", "pill", idx));

    const patternName = state.patterns[Number(light.patternIndex)]?.name || `Pattern ${Number(light.patternIndex || 0)}`;
    const groupLabel = getGroupLabel(light.groupId);
    const body = el("div", "entity-meta");
    body.appendChild(el("div", "entity-title", `GPIO ${light.pin}, Kanal ${light.channel} • ${groupLabel}`));
    if (!outputPins.includes(light.pin)) {
      body.appendChild(el("strong", "", "Inaktiv – bitte einen gültigen Ausgang wählen"));
    }
    body.appendChild(el("div", "entity-copy", `${patternName}, Phase ${light.phase_ms} ms`));
    body.appendChild(el("div", "entity-copy", cycleSummary(state.patterns[light.patternIndex], light.extraPauseMs)));
    const groupChip = el("div", "group-chip", groupLabel);
    groupChip.style.borderColor = accent.border;
    groupChip.style.background = accent.bgSoft;
    groupChip.style.color = accent.text;
    body.appendChild(groupChip);
    item.appendChild(body);

    const actions = el("div", "row item-actions");
    const editBtn = el("button", "btn", "Bearbeiten");
    editBtn.addEventListener("click", () => openLightModal(idx));
    const delBtn = el("button", "btn btn-err", "Löschen");
    delBtn.addEventListener("click", () => {
      if (!confirmDelete(`Ausgang ${idx} (GPIO ${light.pin})`)) return;
      state.lights.splice(idx, 1);
      renderGroups();
      renderLights();
    });
    actions.append(editBtn, delBtn);
    item.appendChild(actions);

    box.appendChild(item);
  });
}

function collectConfigOnly() {
  return {
    version: 2,
    patterns: state.patterns.map(clonePattern),
    groups: state.groups.map(cloneGroup),
    lights: state.lights.map(l => ({...cloneLight(l), patternId: state.patterns[l.patternIndex]?.id}))
  };
}

function collectWifiOnly() {
  const w = state.wifi || {};
  function network(key) {
    const value = {ssid: w[key]?.ssid || ""};
    if ($("#" + key + "-clear").checked) value.password = "";
    else if (w[key]?.password) value.password = w[key].password;
    return value;
  }
  return { enabled: String(w.enabled) !== "false", mode: w.mode || "ap",
    ap: network("ap"), sta: network("sta") };
}

async function saveConfigOnly() {
  const invalid = state.lights.filter(light => !outputPins.includes(light.pin));
  if (invalid.length) {
    toast(`Bitte zuerst ungültige GPIOs korrigieren: ${invalid.map(l => l.pin).join(", ")}`, "err");
    return false;
  }
  const sent = JSON.stringify(collectConfigOnly());
  const r = await fetch("/api/config", {
    method: "PUT",
    headers: { "Content-Type": "application/json" },
    body: sent
  });
  if (!r.ok) { toast(await r.text() || "Speichern fehlgeschlagen (Config)", "err"); return false; }
  savedLogic = sent;
  showDirty();
  toast("Gespeichert und angewendet", "ok");
  return true;
}

async function saveWifiOnly() {
  const wifi = collectWifiOnly();
  if (wifi.mode === "sta" && !wifi.sta.ssid.trim()) {
    toast("Bitte eine WLAN-SSID angeben", "err"); return false;
  }
  const r = await fetch("/api/wifi", {
    method: "PUT", headers: { "Content-Type": "application/json" },
    body: JSON.stringify({ wifi })
  });
  if (!r.ok) { toast(await r.text(), "err"); return false; }
  for (const key of ["ap", "sta"]) {
    delete state.wifi[key].password;
    $("#" + key + "-pass").value = "";
    $("#" + key + "-clear").checked = false;
  }
  toast("WLAN gespeichert", "ok");
  return true;
}

async function applyWifiOnly() {
  if (!await saveWifiOnly()) return;
  if (state.wifi.enabled) openReconnectWindow();
  const r = await fetch("/api/wifi/apply", { method: "POST" });
  toast(r.ok ? "WLAN wird neu gestartet" : "WLAN-Neustart fehlgeschlagen", r.ok ? "ok" : "err");
}

async function importPatternsFromFile(file) {
  if (!file) return;
  try {
    const text = await file.text();
    const importedPatterns = parsePatternsXml(text);
    if (!window.confirm(`Sollen die vorhandenen ${state.patterns.length} Pattern durch ${importedPatterns.length} importierte Pattern ersetzt werden?`)) {
      return;
    }
    const names = new Map();
    for (const l of state.lights) {
      const old = state.patterns[l.patternIndex];
      const matches = importedPatterns.filter(p => p.name === old?.name);
      if (matches.length !== 1 || (names.has(old.name) && names.get(old.name) !== old.id))
        throw new Error("Verwendetes Pattern fehlt oder ist nicht eindeutig: " + old?.name);
      names.set(old.name, old.id);
    }
    let next = nextPatternId();
    for (const p of importedPatterns) p.id = names.get(p.name) ?? next++;
    for (const l of state.lights) l.patternIndex = importedPatterns.findIndex(p => p.id === state.patterns[l.patternIndex].id);
    state.patterns = importedPatterns;
    renderPatterns();
    renderLights();
    toast("Patterns aus XML importiert", "ok");
  } catch (err) {
    toast(`XML-Import fehlgeschlagen: ${err.message}`, "err");
  }
}

async function restoreConfigFromFile(file) {
  if (!file) return;

  try {
    const text = await file.text();
    const parsed = JSON.parse(text);
    const { config, warnings } = normalizeImportedConfig(parsed);
    const wifiChanged = JSON.stringify(collectWifiOnly()) !== JSON.stringify(config.wifi);

    const confirmText = `Soll das Backup mit ${config.patterns.length} Pattern, ${config.groups.length} Gruppen und ${config.lights.length} Ausgängen übernommen werden?${warnings.length ? `\n\nEs gibt ${warnings.length} Warnung(en), die danach auf der Statusseite angezeigt werden.` : ""}`;
    if (!window.confirm(confirmText)) return;

    applyConfigToState(config);
    const configSaved = await saveConfigOnly();
    if (!configSaved) throw new Error("Die Logik-Konfiguration konnte nicht gespeichert werden");

    if (wifiChanged && !await saveWifiOnly()) throw new Error("WLAN konnte nicht gespeichert werden");
    const reportWarnings = warnings.slice();
    if (wifiChanged) {
      reportWarnings.push("WLAN-Daten wurden gespeichert, aber nicht automatisch neu gestartet. Nutze bei Bedarf danach \"WLAN speichern und neu starten\".");
    }
    setRestoreReport(reportWarnings.length ? "warn" : "ok", reportWarnings.length ? "Backup mit Warnungen wiederhergestellt" : "Backup erfolgreich wiederhergestellt", reportWarnings);
    toast(reportWarnings.length ? "Backup mit Warnungen importiert" : "Backup importiert", reportWarnings.length ? "warn" : "ok");
    await loadAll();
  } catch (err) {
    const message = err?.message || String(err);
    setRestoreReport("warn", "Backup konnte nicht vollständig wiederhergestellt werden", [message]);
    toast(`Backup-Restore fehlgeschlagen: ${message}`, "err");
  }
}

const pwmPin = $("#pwm-pin"), pwmLevel = $("#pwm-level");
const pwmControls = $("#pwm-controls"), pwmStatus = $("#pwm-status");
let pwmVisible = false, pwmTimer, pwmRequest, pwmOwned = false;

function renderPwm(data) {
  const pins = data.outputs.map(o => String(o.pin));
  const active = data.mode !== "stop";
  if (Array.from(pwmPin.options, o => o.value).join() !== pins.join()) {
    fillSelectOptions(pwmPin, pins.map(value => ({value, label: "GPIO " + value})),
      pins.includes(pwmPin.value) ? pwmPin.value : pins[0]);
  }
  pwmControls.disabled = !pins.length;
  $("#pwm-stop").disabled = !active;
  if (!active) pwmOwned = false;
  pwmStatus.textContent = active
    ? `GPIO ${data.pin} · ${data.mode === "fade" ? "Fade" : "Testwert"}${data.inverted ? " · invertiert" : ""} · noch ${Math.ceil(data.remaining_ms / 1000)} s`
    : pins.length ? "Kein Test aktiv" : "Keine PWM-Ausgänge eingerichtet";
  const readings = $("#pwm-readings");
  readings.replaceChildren(...data.outputs.map(({pin, level, brightness, activeLow, duty}) => {
    const row = el("div", "pwm-reading" + (pin === data.pin ? " hl" : ""));
    const bar = el("progress");
    bar.max = 255;
    bar.value = brightness ?? level;
    bar.setAttribute("aria-label", "Helligkeit GPIO " + pin);
    const label = el("span", "", "GPIO " + pin);
    if (activeLow) label.append(el("div", "note", "Active Low"));
    if (duty != null) label.append(el("div", "note", "HIGH " + duty + "/256"));
    row.append(label, bar, el("strong", "", level));
    return row;
  }));
}

async function requestPwm(command) {
  clearTimeout(pwmTimer);
  pwmRequest?.abort();
  const controller = new AbortController();
  pwmRequest = controller;
  const timeout = setTimeout(() => controller.abort(), 5000);
  if (command) {
    pwmOwned = command.mode !== "stop";
    pwmControls.disabled = true;
    $("#pwm-stop").disabled = false;
  }
  try {
    const response = await fetch("/api/pwm", {
      signal: controller.signal, cache: "no-store",
      ...(command && { method: "POST", headers: { "Content-Type": "application/json" }, body: JSON.stringify(command) })
    });
    if (!response.ok) throw new Error();
    const data = await response.json();
    if (pwmRequest === controller) renderPwm(data);
  } catch {
    if (pwmRequest !== controller) return;
    pwmStatus.textContent = "Keine Bestätigung vom ESP32. Ein aktiver Test endet automatisch.";
    $("#pwm-readings").replaceChildren();
    pwmControls.disabled = true;
  } finally {
    clearTimeout(timeout);
    if (pwmVisible && pwmRequest === controller) pwmTimer = setTimeout(() => requestPwm(), 500);
  }
}

function leavePwm() {
  pwmVisible = false;
  clearTimeout(pwmTimer);
  pwmRequest?.abort();
  pwmRequest = null;
  if (pwmOwned) {
    pwmOwned = false;
    navigator.sendBeacon("/api/pwm", new Blob([JSON.stringify({ mode: "stop" })], {type: "application/json"}));
  }
}

pwmLevel.oninput = () => $("#pwm-value").textContent = pwmLevel.value;
$("#pwm-off").onclick = () => requestPwm({mode: "level", pin: Number(pwmPin.value), level: 0});
$("#pwm-on").onclick = () => requestPwm({mode: "level", pin: Number(pwmPin.value), level: 255});
$("#pwm-set").onclick = () => requestPwm({mode: "level", pin: Number(pwmPin.value), level: Number(pwmLevel.value), inverted: $("#pwm-invert").checked});
$("#pwm-fade").onclick = () => requestPwm({mode: "fade", pin: Number(pwmPin.value), inverted: $("#pwm-invert").checked});
$("#pwm-stop").onclick = () => requestPwm({mode: "stop"});
function syncPwmVisibility() {
  const visible = !document.hidden && $("#tab-pwm").style.display !== "none";
  if (visible && !pwmVisible) { pwmVisible = true; requestPwm(); }
  else if (!visible && pwmVisible) leavePwm();
}
document.addEventListener("visibilitychange", syncPwmVisibility);
window.addEventListener("pageshow", syncPwmVisibility);
window.addEventListener("pagehide", leavePwm);

document.querySelectorAll(".tab-btn").forEach(button => {
  button.addEventListener("click", () => {
    document.querySelectorAll(".tab-btn").forEach(node => node.classList.remove("active"));
    button.classList.add("active");
    const tab = button.dataset.tab;
    if (tab === "pwm" && !pwmVisible) {
      pwmVisible = true;
      requestPwm();
    } else if (tab !== "pwm" && pwmVisible) leavePwm();
    ["status", "wifi", "patterns", "groups", "lights", "pwm"].forEach(id => {
      $("#tab-" + id).style.display = id === tab ? "" : "none";
    });
  });
});

$("#btn-refresh").addEventListener("click", () => {
  if ($("#dirty").hidden || confirm("Ungespeicherte Änderungen verwerfen?")) loadAll().catch(() => toast("Laden fehlgeschlagen", "err"));
});
$("#btn-reload").addEventListener("click", () => location.reload());
$("#btn-backup-download").addEventListener("click", downloadConfigBackup);
$("#btn-backup-restore").addEventListener("click", () => $("#backup-file").click());
$("#backup-file").addEventListener("change", async e => {
  await restoreConfigFromFile(e.target.files?.[0]);
  e.target.value = "";
});

$("#wifi-enabled").addEventListener("change", e => state.wifi.enabled = (e.target.value === "true"));
$("#wifi-mode").addEventListener("change", e => { state.wifi.mode = e.target.value; $("#sta-hostinfo").style.display = e.target.value === "sta" ? "" : "none"; });
$("#ap-ssid").addEventListener("input", e => { state.wifi.ap = state.wifi.ap || {}; state.wifi.ap.ssid = e.target.value; });
$("#ap-pass").addEventListener("input", e => { state.wifi.ap = state.wifi.ap || {}; state.wifi.ap.password = e.target.value; });
$("#sta-ssid").addEventListener("input", e => { state.wifi.sta = state.wifi.sta || {}; state.wifi.sta.ssid = e.target.value; });
$("#sta-pass").addEventListener("input", e => { state.wifi.sta = state.wifi.sta || {}; state.wifi.sta.password = e.target.value; });

$("#btn-wifi-save").addEventListener("click", saveWifiOnly);
$("#btn-wifi-apply").addEventListener("click", applyWifiOnly);

$("#btn-pat-add").addEventListener("click", () => openPatternModal());
$("#btn-pat-export").addEventListener("click", exportPatternsXml);
$("#btn-pat-import").addEventListener("click", () => $("#pat-import-file").click());
$("#pat-import-file").addEventListener("change", async e => {
  await importPatternsFromFile(e.target.files?.[0]);
  e.target.value = "";
});
$("#btn-pat-save").addEventListener("click", saveConfigOnly);


$("#btn-grp-add").addEventListener("click", () => openGroupModal());
$("#btn-grp-apply").addEventListener("click", saveConfigOnly);

$("#btn-light-add").addEventListener("click", () => openLightModal());
$("#btn-light-save").addEventListener("click", saveConfigOnly);


$("#entity-modal-close").addEventListener("click", closeEntityModal);
$("#entity-modal-cancel").addEventListener("click", closeEntityModal);
$("#entity-modal-backdrop").addEventListener("click", e => {
  if (e.target === $("#entity-modal-backdrop")) closeEntityModal();
});
document.addEventListener("keydown", e => {
  if (e.key === "Escape" && $("#entity-modal-backdrop").classList.contains("open")) {
    closeEntityModal();
  }
});

(async () => {
  renderRestoreReport();

  await loadAll();
})().catch(() => toast("ESP32 nicht erreichbar. Bitte neu laden.", "err"));
