(() => {
  const DATA_DIR = "/data/adb/stealth_devopts";
  const MOD_DIR = "/data/adb/modules/stealth_devopts";
  const PKGS_FILE = `${DATA_DIR}/packages.txt`;
  const CONF_FILE = `${DATA_DIR}/config.sh`;
  const STATUS_FILE = `${DATA_DIR}/status`;
  const PID_FILE = `${DATA_DIR}/daemon.pid`;
  const LOG_FILE = `${DATA_DIR}/log.txt`;
  const CMD_FILE = `${DATA_DIR}/cmd`;

  let cbSeq = 0;
  function exec(cmd) {
    return new Promise((resolve, reject) => {
      if (typeof window.ksu === "undefined" || typeof window.ksu.exec !== "function") {
        reject(new Error("KernelSU WebUI API (window.ksu.exec) not available"));
        return;
      }
      const cbName = `_sd_cb_${Date.now()}_${++cbSeq}`;
      window[cbName] = (errno, stdout, stderr) => {
        delete window[cbName];
        resolve({ errno, stdout: stdout || "", stderr: stderr || "" });
      };
      try {
        window.ksu.exec(cmd, "{}", cbName);
      } catch (err) {
        delete window[cbName];
        reject(err);
      }
    });
  }

  function toBase64(str) {
    const bytes = new TextEncoder().encode(str);
    let bin = "";
    bytes.forEach((b) => { bin += String.fromCharCode(b); });
    return btoa(bin);
  }

  async function writeFile(path, content) {
    const b64 = toBase64(content);
    const res = await exec(`mkdir -p "${DATA_DIR}" && printf '%s' '${b64}' | base64 -d > "${path}.tmp" && mv "${path}.tmp" "${path}"`);
    if (res.errno !== 0) {
      throw new Error(res.stderr || `Failed writing ${path}`);
    }
  }

  let toastTimer = null;
  function showToast(msg) {
    const el = document.getElementById("toast");
    el.textContent = msg;
    el.classList.add("show");
    clearTimeout(toastTimer);
    toastTimer = setTimeout(() => el.classList.remove("show"), 2600);
  }

  // ---- Tabs ----
  const tabs = document.querySelectorAll(".tab");
  const panels = document.querySelectorAll(".panel");
  tabs.forEach((tab) => {
    tab.addEventListener("click", () => {
      tabs.forEach((t) => t.classList.remove("active"));
      panels.forEach((p) => p.classList.remove("active"));
      tab.classList.add("active");
      const target = tab.dataset.tab;
      document.getElementById(`panel-${target}`).classList.add("active");
      if (target === "status") loadStatus();
      if (target === "apps") loadApps();
      if (target === "config") loadConfig();
      if (target === "logs") loadLogs();
    });
  });

  // ---- Status ----
  async function loadStatus() {
    try {
      const cmd = [
        `pid=$(cat "${PID_FILE}" 2>/dev/null)`,
        `if [ -n "$pid" ] && kill -0 "$pid" 2>/dev/null; then echo "RUNNING=1"; echo "PID=$pid"; else echo "RUNNING=0"; echo "PID="; fi`,
        `[ -f "${STATUS_FILE}" ] && cat "${STATUS_FILE}"`,
        `echo "VAL_DEV=$(cmd settings get global development_settings_enabled 2>/dev/null || settings get global development_settings_enabled 2>/dev/null)"`,
        `echo "VAL_ADB=$(cmd settings get global adb_enabled 2>/dev/null || settings get global adb_enabled 2>/dev/null)"`,
        `echo "VAL_WIFI_ADB=$(cmd settings get global adb_wifi_enabled 2>/dev/null || settings get global adb_wifi_enabled 2>/dev/null)"`,
      ].join("; ");

      const { stdout } = await exec(cmd);
      const map = {};
      stdout.split("\n").forEach((line) => {
        const idx = line.indexOf("=");
        if (idx > 0) map[line.slice(0, idx).trim()] = line.slice(idx + 1).trim();
      });

      const running = map.RUNNING === "1";
      const spoofed = map.SPOOFED === "1";
      const watchers = map.WATCHERS || "--";

      const badgeDaemon = document.getElementById("badge-daemon");
      badgeDaemon.textContent = running ? `Running (PID ${map.PID})` : "Stopped";
      badgeDaemon.className = `badge ${running ? "badge-ok" : "badge-err"}`;

      const badgeSpoof = document.getElementById("badge-spoof");
      badgeSpoof.textContent = spoofed ? "Spoofing Active" : "0% Idle";
      badgeSpoof.className = `badge ${spoofed ? "badge-warn" : "badge-muted"}`;

      const badgeEngine = document.getElementById("badge-engine");
      badgeEngine.textContent = watchers;
      badgeEngine.className = `badge ${running ? "badge-info" : "badge-muted"}`;

      document.getElementById("st-daemon").textContent = running ? `Running (${map.PID})` : "Stopped";
      document.getElementById("st-spoof").textContent = spoofed ? "Spoofed (0)" : "Restored";
      document.getElementById("st-watchers").textContent = watchers;
      document.getElementById("st-pkgs").textContent = map.PKG_COUNT || "0";
      document.getElementById("st-sdk").textContent = map.SDK || "--";
      document.getElementById("st-watches").textContent = map.APP_WATCHES || "0";
      document.getElementById("tab-app-count").textContent = map.PKG_COUNT || "0";
      document.getElementById("st-keys").textContent = map.KEYS || "(none)";

      document.getElementById("val-dev").textContent = map.VAL_DEV || "null";
      document.getElementById("val-adb").textContent = map.VAL_ADB || "null";
      document.getElementById("val-wifi-adb").textContent = map.VAL_WIFI_ADB || "null";
    } catch (e) {
      showToast(e.message);
    }
  }

  document.getElementById("btn-refresh-status").addEventListener("click", loadStatus);

  document.getElementById("btn-reload").addEventListener("click", async () => {
    try {
      await exec(`pid=$(cat "${PID_FILE}" 2>/dev/null); [ -n "$pid" ] && kill -HUP "$pid" 2>/dev/null || echo reload > "${CMD_FILE}"`);
      showToast("Reloaded config & watches");
      setTimeout(loadStatus, 350);
    } catch (e) {
      showToast(e.message);
    }
  });

  document.getElementById("btn-restore").addEventListener("click", async () => {
    try {
      await exec(`echo restore > "${CMD_FILE}"`);
      showToast("Force restore requested");
      setTimeout(loadStatus, 500);
    } catch (e) {
      showToast(e.message);
    }
  });

  document.getElementById("btn-restart").addEventListener("click", async () => {
    try {
      await exec(`pid=$(cat "${PID_FILE}" 2>/dev/null); [ -n "$pid" ] && kill -TERM "$pid" 2>/dev/null; sleep 1; nohup "${MOD_DIR}/bin/stealth-devopts" >/dev/null 2>&1 &`);
      showToast("Daemon restarted");
      setTimeout(loadStatus, 1000);
    } catch (e) {
      showToast(e.message);
    }
  });

  // ---- Apps ----
  let allPackages = [];
  let selectedSet = new Set();

  function renderApps() {
    const listEl = document.getElementById("app-list");
    const query = document.getElementById("app-search").value.trim().toLowerCase();
    const onlySelected = document.getElementById("filter-selected").checked;

    const merged = Array.from(new Set([...selectedSet, ...allPackages])).sort((a, b) => {
      const aSel = selectedSet.has(a) ? 0 : 1;
      const bSel = selectedSet.has(b) ? 0 : 1;
      if (aSel !== bSel) return aSel - bSel;
      return a.localeCompare(b);
    });

    const filtered = merged.filter((pkg) => {
      if (onlySelected && !selectedSet.has(pkg)) return false;
      if (query && !pkg.toLowerCase().includes(query)) return false;
      return true;
    });

    document.getElementById("tab-app-count").textContent = String(selectedSet.size);

    if (filtered.length === 0) {
      listEl.innerHTML = `<div class="empty-state">No matching packages</div>`;
      return;
    }

    listEl.innerHTML = "";
    const frag = document.createDocumentFragment();
    filtered.forEach((pkg) => {
      const row = document.createElement("label");
      row.className = "app-item";

      const span = document.createElement("span");
      span.className = "app-pkg";
      span.textContent = pkg;

      const input = document.createElement("input");
      input.type = "checkbox";
      input.className = "toggle";
      input.checked = selectedSet.has(pkg);
      input.addEventListener("change", async () => {
        if (input.checked) selectedSet.add(pkg);
        else selectedSet.delete(pkg);
        await savePackages();
      });

      row.appendChild(span);
      row.appendChild(input);
      frag.appendChild(row);
    });
    listEl.appendChild(frag);
  }

  async function savePackages() {
    try {
      const sorted = Array.from(selectedSet).sort();
      const body = "# One package name per line\n" + sorted.join("\n") + (sorted.length ? "\n" : "");
      await writeFile(PKGS_FILE, body);
      document.getElementById("tab-app-count").textContent = String(selectedSet.size);
      showToast(`Saved ${sorted.length} package(s) — watches updated`);
    } catch (e) {
      showToast(e.message);
    }
  }

  async function loadApps() {
    try {
      const [pkgsRes, pmRes] = await Promise.all([
        exec(`[ -f "${PKGS_FILE}" ] && tr -d '\\r' < "${PKGS_FILE}" | sed 's/#.*//; s/^[[:space:]]*//; s/[[:space:]]*$//; /^$/d'`),
        exec(`pm list packages -3 2>/dev/null | sed 's/^package://' | sort`),
      ]);
      selectedSet = new Set(pkgsRes.stdout.split("\n").map((s) => s.trim()).filter(Boolean));
      allPackages = pmRes.stdout.split("\n").map((s) => s.trim()).filter(Boolean);
      renderApps();
    } catch (e) {
      showToast(e.message);
    }
  }

  document.getElementById("app-search").addEventListener("input", renderApps);
  document.getElementById("filter-selected").addEventListener("change", renderApps);

  document.getElementById("btn-add-pkg").addEventListener("click", async () => {
    const input = document.getElementById("custom-pkg");
    const pkg = input.value.trim();
    if (!/^[A-Za-z][A-Za-z0-9_.]*$/.test(pkg)) {
      showToast("Invalid package name");
      return;
    }
    selectedSet.add(pkg);
    input.value = "";
    renderApps();
    await savePackages();
  });

  // ---- Config ----
  async function loadConfig() {
    try {
      const { stdout } = await exec(`[ -f "${CONF_FILE}" ] && cat "${CONF_FILE}"`);
      const cfg = {
        POLL: "2",
        RESTORE_DELAY: "3",
        LAUNCH_GRACE: "10",
        HOLD_WHILE_RUNNING: "0",
        KEEP_ADB_ON: "0",
        VERIFY_WRITES: "0",
        KEYS: "",
      };
      stdout.split("\n").forEach((raw) => {
        const line = raw.trim();
        if (!line || line.startsWith("#")) return;
        const m = line.match(/^([A-Z0-9_]+)=(.*)$/);
        if (!m) return;
        let val = m[2].trim();
        if ((val.startsWith('"') && val.endsWith('"')) || (val.startsWith("'") && val.endsWith("'"))) {
          val = val.slice(1, -1);
        }
        if (m[1] in cfg) cfg[m[1]] = val;
      });

      document.getElementById("cfg-POLL").value = cfg.POLL;
      document.getElementById("cfg-RESTORE_DELAY").value = cfg.RESTORE_DELAY;
      document.getElementById("cfg-LAUNCH_GRACE").value = cfg.LAUNCH_GRACE;
      document.getElementById("cfg-HOLD_WHILE_RUNNING").checked = cfg.HOLD_WHILE_RUNNING === "1";
      document.getElementById("cfg-KEEP_ADB_ON").checked = cfg.KEEP_ADB_ON === "1";
      document.getElementById("cfg-VERIFY_WRITES").checked = cfg.VERIFY_WRITES === "1";
      document.getElementById("cfg-KEYS").value = cfg.KEYS;
    } catch (e) {
      showToast(e.message);
    }
  }

  document.querySelectorAll(".preset-btn").forEach((btn) => {
    btn.addEventListener("click", () => {
      const preset = btn.dataset.preset;
      if (preset === "all") {
        document.getElementById("cfg-KEYS").value = "";
        document.getElementById("cfg-KEEP_ADB_ON").checked = false;
      } else if (preset === "devonly") {
        document.getElementById("cfg-KEYS").value = "global:development_settings_enabled";
        document.getElementById("cfg-KEEP_ADB_ON").checked = true;
      } else if (preset === "android17") {
        document.getElementById("cfg-KEYS").value = "global:adb_wifi_enabled";
        document.getElementById("cfg-KEEP_ADB_ON").checked = false;
      }
      showToast(`Preset loaded (${preset}) — tap Save to apply`);
    });
  });

  document.getElementById("config-form").addEventListener("submit", async (e) => {
    e.preventDefault();
    const num = (id, fallback) => {
      const v = parseInt(document.getElementById(id).value, 10);
      return Number.isFinite(v) && v >= 0 ? v : fallback;
    };
    const keys = document.getElementById("cfg-KEYS").value.trim().replace(/["'`$\\]/g, "");
    const content = [
      "# Stealth DevOpts configuration",
      `POLL=${num("cfg-POLL", 2)}`,
      `RESTORE_DELAY=${num("cfg-RESTORE_DELAY", 3)}`,
      `LAUNCH_GRACE=${num("cfg-LAUNCH_GRACE", 10)}`,
      `HOLD_WHILE_RUNNING=${document.getElementById("cfg-HOLD_WHILE_RUNNING").checked ? 1 : 0}`,
      `KEEP_ADB_ON=${document.getElementById("cfg-KEEP_ADB_ON").checked ? 1 : 0}`,
      `VERIFY_WRITES=${document.getElementById("cfg-VERIFY_WRITES").checked ? 1 : 0}`,
      `KEYS="${keys}"`,
      "",
    ].join("\n");

    try {
      await writeFile(CONF_FILE, content);
      showToast("Config saved & applied");
    } catch (err) {
      showToast(err.message);
    }
  });

  // ---- Logs ----
  async function loadLogs() {
    try {
      const { stdout } = await exec(`[ -f "${LOG_FILE}" ] && tail -n 150 "${LOG_FILE}" || echo "(no logs yet)"`);
      const el = document.getElementById("log-output");
      el.textContent = stdout.trim() || "(empty)";
      el.scrollTop = el.scrollHeight;
    } catch (e) {
      showToast(e.message);
    }
  }

  document.getElementById("btn-refresh-logs").addEventListener("click", loadLogs);
  document.getElementById("btn-clear-logs").addEventListener("click", async () => {
    try {
      await exec(`: > "${LOG_FILE}"`);
      showToast("Logs cleared");
      loadLogs();
    } catch (e) {
      showToast(e.message);
    }
  });

  loadStatus();
})();
