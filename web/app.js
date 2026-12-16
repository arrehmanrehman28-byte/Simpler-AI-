(() => {
  "use strict";

  const STORAGE_CHATS = "simpler_ai_chats_v1";
  const STORAGE_THEME = "simpler_ai_theme_v1";
  const STORAGE_SETTINGS = "simpler_ai_settings_v1";
  const STORAGE_API_KEY = "simpler_ai_api_key_v1";

  const state = {
    view: "chat",
    models: [],
    aliases: [],
    system: null,
    active: null,
    lastRenderedActiveName: "",
    selectedModel: "",
    chats: [],
    activeChatId: null,
    streaming: false,
    abortCtrl: null,
    pullPolling: null,
    pullActive: false,
    planTimer: null,
    lastPlan: null,
    settings: {
      systemPrompt: "",
      temperature: null, // null = auto
      topP: null,        // null = auto
      maxRam: "",
      kvCache: "auto",
      flashAttn: "auto",
      keepAlive: "5m",
      strictRam: true,
    },
  };

  const $ = (id) => document.getElementById(id);

  // --- Formatting helpers ---
  function fmtBytes(b) {
    const n = Number(b) || 0;
    const units = ["B", "KiB", "MiB", "GiB", "TiB"];
    let v = n;
    let i = 0;
    while (v >= 1024 && i < units.length - 1) { v /= 1024; i++; }
    if (i === 0) return `${Math.round(v)} B`;
    if (i === 1) return `${Math.round(v)} KiB`;
    if (i === 2) return `${v.toFixed(1)} MiB`;
    return `${v.toFixed(2)} ${units[i]}`;
  }

  function fmtDur(sec) {
    const s = Math.max(0, Math.floor(Number(sec) || 0));
    if (s === 0) return "0s";
    const h = Math.floor(s / 3600);
    const m = Math.floor((s % 3600) / 60);
    const r = s % 60;
    if (h > 0) return m > 0 ? `${h}h ${m}m` : `${h}h`;
    if (m > 0) return r > 0 ? `${m}m ${r}s` : `${m}m`;
    return `${r}s`;
  }

  function fmtCtxShort(n) {
    const v = Number(n) || 0;
    if (v >= 1024 && v % 1024 === 0) return `${v / 1024}K`;
    return v ? v.toLocaleString() : "—";
  }

  function esc(str) {
    return String(str ?? "")
      .replace(/&/g, "&amp;")
      .replace(/</g, "&lt;")
      .replace(/>/g, "&gt;")
      .replace(/"/g, "&quot;");
  }

  function toast(msg, kind = "info") {
    const el = document.createElement("div");
    el.className = `toast${kind === "info" ? "" : " " + kind}`;
    el.textContent = msg;
    $("toastStack").appendChild(el);
    setTimeout(() => {
      el.style.opacity = "0";
      el.style.transition = "opacity 0.2s ease";
      setTimeout(() => el.remove(), 220);
    }, 3400);
  }

  async function copyText(text, label = "Copied to clipboard") {
    try {
      await navigator.clipboard.writeText(text);
      toast(label);
    } catch {
      const ta = document.createElement("textarea");
      ta.value = text;
      ta.style.position = "fixed";
      ta.style.opacity = "0";
      document.body.appendChild(ta);
      ta.select();
      document.execCommand("copy");
      ta.remove();
      toast(label);
    }
  }

  // --- Safe, zero-dependency Markdown renderer ---
  function renderInline(raw) {
    const codeTokens = [];
    let s = raw.replace(/`([^`\n]+)`/g, (_, code) => {
      const idx = codeTokens.length;
      codeTokens.push(`<code>${esc(code)}</code>`);
      return `\u0000C${idx}\u0000`;
    });
    s = esc(s);
    s = s.replace(/\[([^\]]+)\]\((https?:\/\/[^\s)]+)\)/g, '<a href="$2" target="_blank" rel="noopener noreferrer">$1</a>');
    s = s.replace(/\*\*([^*]+)\*\*/g, "<strong>$1</strong>");
    s = s.replace(/(^|[^*])\*([^*\n]+)\*/g, "$1<em>$2</em>");
    s = s.replace(/~~([^~]+)~~/g, "<del>$1</del>");
    s = s.replace(/\u0000C(\d+)\u0000/g, (_, i) => codeTokens[Number(i)]);
    return s;
  }

  function renderMarkdown(md) {
    const text = String(md || "").replace(/\r\n/g, "\n");
    const blocks = [];
    const fenceRe = /```([a-zA-Z0-9_+-]*)\n([\s\S]*?)```/g;
    let last = 0;
    let m;
    while ((m = fenceRe.exec(text)) !== null) {
      if (m.index > last) blocks.push({ type: "md", text: text.slice(last, m.index) });
      blocks.push({ type: "code", lang: m[1] || "text", code: m[2].replace(/\n$/, "") });
      last = fenceRe.lastIndex;
    }
    if (last < text.length) {
      const tail = text.slice(last);
      const openFence = tail.match(/```([a-zA-Z0-9_+-]*)\n([\s\S]*)$/);
      if (openFence) {
        if (openFence.index > 0) blocks.push({ type: "md", text: tail.slice(0, openFence.index) });
        blocks.push({ type: "code", lang: openFence[1] || "text", code: openFence[2] });
      } else {
        blocks.push({ type: "md", text: tail });
      }
    }

    let html = "";
    for (const blk of blocks) {
      if (blk.type === "code") {
        const encoded = encodeURIComponent(blk.code);
        html += `<div class="code-block"><div class="code-head"><span>${esc(blk.lang)}</span>` +
          `<button class="btn-link copy-code-btn" type="button" data-code="${encoded}">Copy</button></div>` +
          `<pre><code>${esc(blk.code)}</code></pre></div>`;
        continue;
      }
      const lines = blk.text.split("\n");
      let i = 0;
      while (i < lines.length) {
        const line = lines[i];
        if (!line.trim()) { i++; continue; }
        const hm = line.match(/^(#{1,3})\s+(.*)$/);
        if (hm) {
          const lvl = hm[1].length;
          html += `<h${lvl}>${renderInline(hm[2])}</h${lvl}>`;
          i++;
          continue;
        }
        if (/^---+$/.test(line.trim())) {
          html += "<hr>";
          i++;
          continue;
        }
        if (line.startsWith("> ")) {
          const q = [];
          while (i < lines.length && lines[i].startsWith("> ")) {
            q.push(renderInline(lines[i].slice(2)));
            i++;
          }
          html += `<blockquote>${q.join("<br>")}</blockquote>`;
          continue;
        }
        if (/^[-*]\s+/.test(line)) {
          html += "<ul>";
          while (i < lines.length && /^[-*]\s+/.test(lines[i])) {
            html += `<li>${renderInline(lines[i].replace(/^[-*]\s+/, ""))}</li>`;
            i++;
          }
          html += "</ul>";
          continue;
        }
        if (/^\d+\.\s+/.test(line)) {
          html += "<ol>";
          while (i < lines.length && /^\d+\.\s+/.test(lines[i])) {
            html += `<li>${renderInline(lines[i].replace(/^\d+\.\s+/, ""))}</li>`;
            i++;
          }
          html += "</ol>";
          continue;
        }
        if (line.includes("|") && i + 1 < lines.length && /^\s*\|?\s*:?-{2,}:?\s*(\|\s*:?-{2,}:?\s*)+\|?\s*$/.test(lines[i + 1])) {
          const splitRow = (r) => r.trim().replace(/^\|/, "").replace(/\|$/, "").split("|").map((c) => renderInline(c.trim()));
          const headers = splitRow(line);
          i += 2;
          let tbl = `<table><thead><tr>${headers.map((h) => `<th>${h}</th>`).join("")}</tr></thead><tbody>`;
          while (i < lines.length && lines[i].includes("|") && lines[i].trim()) {
            const cells = splitRow(lines[i]);
            tbl += `<tr>${cells.map((c) => `<td>${c}</td>`).join("")}</tr>`;
            i++;
          }
          tbl += "</tbody></table>";
          html += tbl;
          continue;
        }
        const para = [];
        while (
          i < lines.length &&
          lines[i].trim() &&
          !/^(#{1,3}\s|[-*]\s|\d+\.\s|>\s|---+$)/.test(lines[i])
        ) {
          para.push(renderInline(lines[i]));
          i++;
        }
        html += `<p>${para.join("<br>")}</p>`;
      }
    }
    return html;
  }

  // Split inline <think>...</think> blocks emitted by reasoning models.
  function splitReasoning(content, explicitReasoning) {
    let think = explicitReasoning || "";
    let body = content || "";
    const openIdx = body.indexOf("<think>");
    if (openIdx !== -1) {
      const closeIdx = body.indexOf("</think>", openIdx + 7);
      if (closeIdx !== -1) {
        const inner = body.slice(openIdx + 7, closeIdx).trim();
        think = think ? `${think}\n${inner}` : inner;
        body = (body.slice(0, openIdx) + body.slice(closeIdx + 8)).trimStart();
      } else {
        const inner = body.slice(openIdx + 7);
        think = think ? `${think}\n${inner}` : inner;
        body = body.slice(0, openIdx);
      }
    }
    return { think, body };
  }

  // --- API client (relative URLs for proxy/preview compatibility) ---
  async function api(method, path, body) {
    const opts = { method, headers: { Accept: "application/json" } };
    const apiKey = sessionStorage.getItem(STORAGE_API_KEY) || "";
    if (apiKey) opts.headers["Authorization"] = `Bearer ${apiKey}`;
    if (body !== undefined) {
      opts.headers["Content-Type"] = "application/json";
      opts.body = JSON.stringify(body);
    }
    const res = await fetch(path, opts);
    let data = null;
    try { data = await res.json(); } catch { data = null; }
    if (res.status === 401 && !window.__simplerAuthPrompting) {
      window.__simplerAuthPrompting = true;
      const entered = window.prompt("This Simpler AI server requires an API key. Enter it for this browser session:");
      window.__simplerAuthPrompting = false;
      if (entered) {
        sessionStorage.setItem(STORAGE_API_KEY, entered.trim());
        return api(method, path, body);
      }
    }
    if (!res.ok) {
      const msg = data?.error?.message || `HTTP ${res.status}`;
      throw new Error(msg);
    }
    return data;
  }

  // --- Persistence ---
  function loadLocalState() {
    try {
      const saved = JSON.parse(localStorage.getItem(STORAGE_CHATS) || "[]");
      if (Array.isArray(saved)) state.chats = saved.slice(0, 40);
    } catch { state.chats = []; }
    try {
      const s = JSON.parse(localStorage.getItem(STORAGE_SETTINGS) || "{}");
      Object.assign(state.settings, s);
    } catch { /* defaults */ }
    const theme = localStorage.getItem(STORAGE_THEME) || "dark";
    applyTheme(theme, false);
  }

  function saveChats() {
    try { localStorage.setItem(STORAGE_CHATS, JSON.stringify(state.chats.slice(0, 40))); } catch { /* quota */ }
  }

  function saveSettings() {
    try { localStorage.setItem(STORAGE_SETTINGS, JSON.stringify(state.settings)); } catch { /* quota */ }
  }

  function applyTheme(theme, persist = true) {
    const light = theme === "light";
    document.documentElement.dataset.theme = light ? "light" : "dark";
    $("themeIconSun").hidden = light;
    $("themeIconMoon").hidden = !light;
    if (persist) localStorage.setItem(STORAGE_THEME, light ? "light" : "dark");
  }

  // --- Navigation ---
  function setView(view) {
    state.view = view;
    document.querySelectorAll(".nav-item").forEach((btn) => {
      const active = btn.dataset.view === view;
      btn.classList.toggle("active", active);
      btn.setAttribute("aria-selected", String(active));
    });
    $("viewChat").hidden = view !== "chat";
    $("viewModels").hidden = view !== "models";
    $("viewMemory").hidden = view !== "memory";
    $("chatTopControls").hidden = view !== "chat";
    $("controlsToggleBtn").hidden = view !== "chat";
    $("viewTitle").hidden = view === "chat";
    $("viewTitle").textContent = view === "models" ? "Models" : "Memory & System";
    closeSidebar();

    if (view === "models") {
      refreshModels();
      refreshAliases();
      pollPullStatus();
    } else if (view === "memory") {
      refreshSystem();
      refreshLogs();
      schedulePlan(0);
    }
  }

  function openSidebar() {
    $("sidebar").classList.add("open");
    $("sidebarBackdrop").hidden = false;
  }

  function closeSidebar() {
    $("sidebar").classList.remove("open");
    $("sidebarBackdrop").hidden = true;
  }

  // --- Telemetry & Status ---
  async function refreshPs() {
    if (document.hidden) return;
    try {
      const data = await api("GET", "/api/ps");
      state.active = data.models && data.models.length > 0 ? data.models[0] : null;
      renderTelemetry(true);
    } catch {
      renderTelemetry(false);
    }
  }

  function renderTelemetry(online) {
    const dot = $("statusDot");
    const unloadBtn = $("quickUnloadBtn");
    const meter = $("statusMeter");

    if (!online) {
      dot.className = "status-dot offline";
      $("statusModel").textContent = "Daemon offline";
      $("statusSub").textContent = "Run `simpler serve` to reconnect";
      meter.style.width = "0%";
      meter.className = "meter-fill";
      $("statusRam").textContent = "—";
      $("statusMeta").textContent = "offline";
      unloadBtn.hidden = true;
      updateTopModelBar();
      return;
    }

    const m = state.active;
    if (!m) {
      dot.className = "status-dot";
      $("statusModel").textContent = "Idle";
      $("statusSub").textContent = "No model loaded in RAM";
      meter.style.width = "0%";
      meter.className = "meter-fill";
      const avail = state.system?.hardware?.ram_available_bytes;
      $("statusRam").textContent = avail ? `${fmtBytes(avail)} free` : "0 B";
      $("statusMeta").textContent = "ready";
      unloadBtn.hidden = true;
      $("ctrlActivePlan").hidden = true;
    } else {
      const p = m.plan || {};
      const rss = m.rss_bytes || 0;
      const bud = p.ram_budget_bytes || 1;
      const pct = Math.min(100, Math.round((Math.max(rss, 0) / bud) * 100));
      dot.className = pct >= 90 ? "status-dot warn" : "status-dot online";
      $("statusModel").textContent = m.name;
      const kv = p.kv_cache_k === p.kv_cache_v ? p.kv_cache_k : `${p.kv_cache_k}/${p.kv_cache_v}`;
      const exp = m.keep_alive_sec <= 0
        ? "pinned"
        : m.active_requests > 0
          ? "active"
          : `unloads ${fmtDur(m.expires_in_sec)}`;
      $("statusSub").textContent = `${fmtCtxShort(p.n_ctx)} ctx · ${kv || "f16"} · ${p.n_gpu_layers}/${p.n_layers} GPU`;
      meter.style.width = `${Math.max(pct, 2)}%`;
      meter.className = `meter-fill${pct >= 95 ? " danger" : pct >= 78 ? " warn" : ""}`;
      $("statusRam").textContent = `${fmtBytes(rss)} / ${fmtBytes(bud)}`;
      $("statusMeta").textContent = exp;
      unloadBtn.hidden = false;
      renderActivePlanDrawer(m);
    }

    updateTopModelBar();
    const activeName = online && state.active ? state.active.name : "";
    if (activeName !== state.lastRenderedActiveName) {
      state.lastRenderedActiveName = activeName;
      renderInstalledTable();
    }
  }

  function renderActivePlanDrawer(m) {
    const p = m.plan || {};
    $("ctrlActivePlan").hidden = false;
    const rows = [
      ["PID", m.pid],
      ["Context", `${(p.n_ctx || 0).toLocaleString()} / ${(p.n_ctx_train || 0).toLocaleString()}`],
      ["GPU layers", `${p.n_gpu_layers} / ${p.n_layers}`],
      ["KV cache", `K=${p.kv_cache_k} V=${p.kv_cache_v} (${fmtBytes(p.kv_cache_bytes)})`],
      ["Flash Attn", p.flash_attn],
      ["Est. RAM", `${fmtBytes(p.est_ram_bytes)} / ${fmtBytes(p.ram_budget_bytes)}`],
      ["Template", p.jinja ? "embedded (--jinja)" : (p.chat_template || "default")],
      ["Preset", `${p.sampling?.family || "default"} (T=${p.sampling?.temperature})`],
      ["mmap / mlock", `${p.mmap ? "on" : "off"} / ${p.mlock ? "on" : "off"}`],
    ];
    $("ctrlPlanKv").innerHTML = rows
      .map(([k, v]) => `<div class="kv-row"><dt>${esc(k)}</dt><dd>${esc(v)}</dd></div>`)
      .join("");
  }

  function updateTopModelBar() {
    const sel = $("modelSelect");
    const current = state.selectedModel;
    const activeName = state.active?.name || "";
    const loadBtn = $("topLoadBtn");
    const badge = $("topPlanBadge");

    if (sel.options.length > 0 && current && sel.value !== current) {
      sel.value = current;
    }

    if (!current || state.models.length === 0) {
      loadBtn.hidden = true;
      badge.hidden = true;
      return;
    }

    if (activeName && activeName === current) {
      loadBtn.hidden = true;
      const p = state.active.plan || {};
      const kv = p.kv_cache_k === p.kv_cache_v ? p.kv_cache_k : `${p.kv_cache_k}/${p.kv_cache_v}`;
      badge.textContent = `${fmtCtxShort(p.n_ctx)} ctx · ${kv} · FA ${p.flash_attn}`;
      badge.hidden = false;
    } else {
      loadBtn.hidden = false;
      loadBtn.textContent = "Load";
      badge.hidden = true;
    }
  }

  // --- Models & Aliases ---
  async function refreshModels() {
    try {
      const data = await api("GET", "/api/models");
      state.models = data.models || [];
      $("modelsCountPill").textContent = String(state.models.length);

      if (!state.selectedModel || !state.models.some((m) => m.name === state.selectedModel)) {
        state.selectedModel = state.active?.name || state.models[0]?.name || "";
      }

      const sel = $("modelSelect");
      const planSel = $("planModel");
      if (state.models.length === 0) {
        sel.innerHTML = `<option value="">No models installed</option>`;
        planSel.innerHTML = `<option value="">No models installed</option>`;
      } else {
        const opts = state.models
          .map((m) => `<option value="${esc(m.name)}">${esc(m.name)} (${esc(m.quantization)})</option>`)
          .join("");
        sel.innerHTML = opts;
        sel.value = state.selectedModel;
        const prevPlan = planSel.value;
        planSel.innerHTML = opts;
        planSel.value = state.models.some((m) => m.name === prevPlan) ? prevPlan : state.selectedModel;
      }

      renderInstalledTable();
      renderAliasGrid();
      updateEmptyState();
      updateTopModelBar();
      if (state.view === "memory") schedulePlan(0);
    } catch (e) {
      toast(`Failed to load models: ${e.message}`, "error");
    }
  }

  function renderInstalledTable() {
    const tbody = $("installedTbody");
    const total = state.models.reduce((acc, m) => acc + (m.size_bytes || 0), 0);
    const dir = state.system?.config?.models_dir || "~/.simpler-ai/models";
    $("installedSummary").textContent = `${state.models.length} model${state.models.length === 1 ? "" : "s"} · ${fmtBytes(total)} · ${dir}`;

    if (state.models.length === 0) {
      $("installedEmpty").hidden = false;
      $("installedTableWrap").hidden = true;
      return;
    }
    $("installedEmpty").hidden = true;
    $("installedTableWrap").hidden = false;

    const activeName = state.active?.name || "";
    tbody.innerHTML = state.models
      .map((m) => {
        const isLoaded = m.name === activeName;
        const sha = m.sha256 ? m.sha256.slice(0, 12) : "—";
        const tpl = m.has_chat_template
          ? `<span class="badge green">embedded</span>`
          : `<span class="badge">fallback</span>`;
        return `<tr>
          <td><div class="model-cell">
            <span class="model-cell-name">${esc(m.name)}${isLoaded ? ' <span class="badge green">loaded</span>' : ""}</span>
            <span class="model-cell-sha mono">sha256:${esc(sha)}</span>
          </div></td>
          <td>${esc(m.architecture || "—")}</td>
          <td class="mono">${esc(m.quantization || "—")}</td>
          <td class="mono">${esc(fmtBytes(m.size_bytes))}</td>
          <td class="mono">${esc(fmtCtxShort(m.context_length))}</td>
          <td>${tpl}</td>
          <td class="col-actions"><div class="btn-row" style="justify-content:flex-end">
            <button class="btn btn-subtle btn-sm" data-act="chat" data-model="${esc(m.name)}" type="button">Chat</button>
            <button class="btn btn-ghost btn-sm" data-act="plan" data-model="${esc(m.name)}" type="button">Plan</button>
            <button class="btn btn-ghost btn-sm" data-act="${isLoaded ? "unload" : "load"}" data-model="${esc(m.name)}" type="button">${isLoaded ? "Unload" : "Load"}</button>
            <button class="btn btn-ghost btn-sm" data-act="rm" data-model="${esc(m.name)}" type="button">Remove</button>
          </div></td>
        </tr>`;
      })
      .join("");
  }

  async function refreshAliases() {
    try {
      const data = await api("GET", "/api/aliases");
      state.aliases = data.aliases || [];
      renderAliasGrid();
    } catch { /* ignore */ }
  }

  function renderAliasGrid() {
    const q = ($("aliasSearch").value || "").trim().toLowerCase();
    const installed = new Set(state.models.map((m) => m.name.toLowerCase()));
    const filtered = state.aliases.filter((a) =>
      !q ||
      a.name.toLowerCase().includes(q) ||
      a.description.toLowerCase().includes(q) ||
      a.repo.toLowerCase().includes(q)
    );
    $("aliasGrid").innerHTML = filtered
      .map((a) => {
        const has = installed.has(a.name.toLowerCase());
        return `<div class="alias-card">
          <div class="alias-top">
            <span class="alias-name">${esc(a.name)}</span>
            <span class="badge mono">${esc(a.approx_size)}</span>
          </div>
          <div class="alias-desc">${esc(a.description)}</div>
          <div class="alias-foot">
            <span class="alias-repo mono" title="${esc(a.repo)}">${esc(a.repo)}</span>
            ${has
              ? `<span class="badge green">Installed</span>`
              : `<button class="btn btn-subtle btn-sm" data-pull="${esc(a.name)}" type="button" ${state.pullActive ? "disabled" : ""}>Pull</button>`}
          </div>
        </div>`;
      })
      .join("");
  }

  async function startPull(spec, name = "") {
    if (!spec.trim()) return;
    try {
      await api("POST", "/api/pull", { spec: spec.trim(), name: name.trim() });
      $("pullSpec").value = "";
      $("pullName").value = "";
      state.pullActive = true;
      $("pullSubmitBtn").disabled = true;
      renderAliasGrid();
      pollPullStatus();
      if (!state.pullPolling) {
        state.pullPolling = setInterval(pollPullStatus, 900);
      }
      toast(`Started pulling ${spec.trim()}`);
    } catch (e) {
      toast(e.message, "error");
    }
  }

  async function pollPullStatus() {
    try {
      const p = await api("GET", "/api/pull");
      const banner = $("pullBanner");
      const meter = $("pullMeter");
      if (p.status === "idle") {
        banner.hidden = true;
        stopPullPolling();
        return;
      }
      banner.hidden = false;
      $("pullBannerTitle").textContent =
        p.status === "pulling" ? `Pulling ${p.name || p.spec}…` :
        p.status === "done" ? `Pulled ${p.name || p.spec}` :
        `Pull failed: ${p.name || p.spec}`;
      const elapsed = p.elapsed_sec != null ? fmtDur(p.elapsed_sec) : "";
      const bytes = p.bytes_downloaded > 0 ? fmtBytes(p.bytes_downloaded) : "";
      $("pullBannerMeta").textContent = [bytes, elapsed].filter(Boolean).join(" · ");
      $("pullBannerMsg").textContent = p.message || "";

      if (p.status === "pulling") {
        state.pullActive = true;
        $("pullSubmitBtn").disabled = true;
        meter.className = "meter-fill indeterminate";
        meter.style.width = "";
      } else {
        const wasActive = state.pullActive;
        state.pullActive = false;
        $("pullSubmitBtn").disabled = false;
        meter.className = p.status === "done" ? "meter-fill" : "meter-fill danger";
        meter.style.width = "100%";
        stopPullPolling();
        if (wasActive) {
          if (p.status === "done") {
            toast(`Pulled ${p.name}`);
            refreshModels();
          } else {
            toast(p.message || "Pull failed", "error");
            renderAliasGrid();
          }
        }
      }
    } catch {
      stopPullPolling();
    }
  }

  function stopPullPolling() {
    if (state.pullPolling) {
      clearInterval(state.pullPolling);
      state.pullPolling = null;
    }
  }

  // --- Load / Unload ---
  function currentRuntimeOptions() {
    const o = {
      kv_cache: state.settings.kvCache || "auto",
      flash_attn: state.settings.flashAttn || "auto",
      keep_alive: state.settings.keepAlive || "5m",
      strict_ram: Boolean(state.settings.strictRam),
    };
    if (state.settings.maxRam.trim()) o.max_ram = state.settings.maxRam.trim();
    return o;
  }

  async function loadModel(name, options = currentRuntimeOptions(), forceReload = false) {
    if (!name) return false;
    toast(`Loading ${name}…`);
    try {
      const res = await api("POST", "/api/load", { model: name, options, force_reload: forceReload });
      state.active = res.model;
      state.selectedModel = name;
      renderTelemetry(true);
      const p = res.model?.plan || {};
      toast(`Ready: ${name} · ${fmtCtxShort(p.n_ctx)} ctx · ${fmtBytes(p.est_ram_bytes)}`);
      return true;
    } catch (e) {
      toast(e.message, "error");
      return false;
    }
  }

  async function unloadModel() {
    try {
      const res = await api("POST", "/api/stop", { force: true });
      state.active = null;
      renderTelemetry(true);
      if (res.unloaded) toast(`Unloaded ${res.unloaded}`);
    } catch (e) {
      toast(e.message, "error");
    }
  }

  // --- Memory Planner & System ---
  async function refreshSystem() {
    try {
      const data = await api("GET", "/api/system");
      state.system = data;
      $("versionBadge").textContent = `v${data.version || "0.1.1"}`;
      const hw = data.hardware || {};
      const cfg = data.config || {};

      const isMock = (cfg.backend_path || "").includes("mock_llama_server");
      $("previewTag").hidden = !isMock;

      // Calibrate planner RAM slider to host total RAM.
      const totalGiB = Math.max(2, Math.ceil((hw.ram_total_bytes || 8 * 1024 ** 3) / 1024 ** 3));
      $("planRamSlider").max = String(totalGiB);
      if (!$("planRamInput").value) {
        const defVal = Math.max(0.5, Math.min(totalGiB, Math.floor((hw.ram_available_bytes || 0) / (1024 ** 3) * 4) / 4));
        $("planRamSlider").value = String(defVal || 2);
      }

      const gpuStr = (hw.gpus && hw.gpus.length > 0)
        ? hw.gpus.map((g) => `${g.name} (${g.free_vram} / ${g.total_vram}${g.unified ? ", unified" : ""})`).join("; ")
        : "None detected (CPU)";
      const apiUrl = `${location.origin}/v1`;

      const rows = [
        ["CPU cores", `${hw.cpu_cores || 1} physical`],
        ["RAM", `${hw.ram_available || "—"} avail / ${hw.ram_total || "—"}${hw.cgroup_limited ? " (cgroup)" : ""}`],
        ["Swap", hw.swap_total_bytes ? `${fmtBytes(hw.swap_free_bytes)} free / ${fmtBytes(hw.swap_total_bytes)}` : "None"],
        ["GPU", gpuStr],
        ["Backend", cfg.backend_path || "Not found (install llama-server)"],
        ["OpenAI API", apiUrl],
        ["Models dir", cfg.models_dir || "~/.simpler-ai/models"],
        ["Config", cfg.config_path || "~/.simpler-ai/config.yaml"],
        ["Default cap", cfg.max_ram_bytes ? fmtBytes(cfg.max_ram_bytes) : "auto"],
        ["Keep-alive", cfg.keep_alive_sec ? fmtDur(cfg.keep_alive_sec) : "never"],
      ];
      $("hwList").innerHTML = rows
        .map(([k, v]) => `<div class="kv-row"><dt>${esc(k)}</dt><dd>${esc(v)}</dd></div>`)
        .join("");

      updateEmptyState();
    } catch { /* ignore */ }
  }

  async function refreshLogs() {
    try {
      const data = await api("GET", "/api/logs?lines=120");
      const pre = $("logsPre");
      pre.textContent = data.logs && data.logs.trim() ? data.logs : "No backend logs recorded yet.";
      pre.scrollTop = pre.scrollHeight;
    } catch (e) {
      $("logsPre").textContent = `Unable to fetch logs: ${e.message}`;
    }
  }

  function gatherPlannerOptions() {
    const opts = {
      kv_cache: $("planKv").value,
      flash_attn: $("planFa").value,
      ctx_size: Number($("planCtx").value) || 0,
      strict_ram: $("planStrict").checked,
      mmap: $("planMmap").checked,
      keep_alive: state.settings.keepAlive || "5m",
    };
    const ramText = $("planRamInput").value.trim();
    if (ramText) opts.max_ram = ramText;
    const ngl = $("planNgl").value.trim().toLowerCase();
    opts.gpu_layers = ngl === "" || ngl === "auto" ? -1 : Math.max(0, Number(ngl) || 0);
    return opts;
  }

  function schedulePlan(delay = 160) {
    clearTimeout(state.planTimer);
    state.planTimer = setTimeout(runPlan, delay);
  }

  async function runPlan() {
    const model = $("planModel").value;
    if (!model) {
      $("planEmpty").hidden = false;
      $("planResult").hidden = true;
      $("planError").hidden = true;
      $("planLoadBtn").disabled = true;
      return;
    }
    const opts = gatherPlannerOptions();
    try {
      const data = await api("POST", "/api/plan", { model, options: opts });
      const p = data.plan;
      state.lastPlan = { model, opts, plan: p };
      $("planEmpty").hidden = true;
      if (!p.ok) {
        $("planResult").hidden = true;
        $("planError").hidden = false;
        $("planError").textContent = p.error || "Model cannot fit inside the selected budget.";
        $("planLoadBtn").disabled = true;
        return;
      }
      $("planError").hidden = true;
      $("planResult").hidden = false;
      $("planLoadBtn").disabled = false;

      $("kpiCtx").textContent = (p.n_ctx || 0).toLocaleString();
      $("kpiCtxSub").textContent = `of ${(p.n_ctx_train || 0).toLocaleString()} trained`;
      const fullOffload = p.n_gpu_layers > p.n_layers;
      $("kpiGpu").textContent = `${p.n_gpu_layers}/${p.n_layers}`;
      $("kpiGpuSub").textContent = fullOffload ? "Full + output head" : (p.n_gpu_layers > 0 ? "Partial offload" : "CPU only");
      const kvStr = p.kv_cache_k === p.kv_cache_v ? p.kv_cache_k : `${p.kv_cache_k}/${p.kv_cache_v}`;
      $("kpiKv").textContent = kvStr;
      $("kpiKvSub").textContent = `Flash Attn: ${p.flash_attn}`;
      $("kpiRam").textContent = fmtBytes(p.est_ram_bytes);
      $("kpiRamSub").textContent = `cap ${fmtBytes(p.ram_budget_bytes)}`;

      const bud = Math.max(p.ram_budget_bytes || 1, p.est_ram_bytes || 1);
      const weightsRam = Math.max(0, (p.est_ram_bytes || 0) - (p.kv_cache_bytes || 0) - (p.compute_buffer_bytes || 0) - (p.runtime_overhead_bytes || 0));
      const segments = [
        { cls: "seg-weights", label: "Weights", val: p.est_vram_bytes > 0 && !p.unified_memory ? weightsRam : Math.min(p.weight_bytes, p.est_ram_bytes) },
        { cls: "seg-kv", label: "KV cache", val: p.kv_cache_bytes },
        { cls: "seg-compute", label: "Compute", val: p.compute_buffer_bytes },
        { cls: "seg-overhead", label: "Overhead", val: p.runtime_overhead_bytes },
      ];
      // Normalize segments against est_ram_bytes when discrete GPU offloads part of KV/compute.
      const segSum = segments.reduce((a, s) => a + s.val, 0);
      const scale = segSum > p.est_ram_bytes && p.est_vram_bytes > 0 && !p.unified_memory
        ? p.est_ram_bytes / segSum
        : 1;

      $("planRamBar").innerHTML = segments
        .map((s) => `<div class="seg ${s.cls}" style="width:${((s.val * scale) / bud) * 100}%" title="${s.label}: ${fmtBytes(s.val * scale)}"></div>`)
        .join("");
      const free = Math.max(0, p.ram_budget_bytes - p.est_ram_bytes);
      $("planRamFrac").textContent = `${Math.round((p.est_ram_bytes / Math.max(1, p.ram_budget_bytes)) * 100)}% used · ${fmtBytes(free)} headroom`;
      $("planRamLegend").innerHTML = segments
        .map((s) => `<span class="legend-item"><span class="legend-dot ${s.cls}"></span>${s.label} <span class="mono muted">${fmtBytes(s.val * scale)}</span></span>`)
        .join("");

      if (p.vram_budget_bytes > 0) {
        $("planVramBlock").hidden = false;
        $("planVramLabel").textContent = p.unified_memory ? "Unified GPU working set" : "Discrete GPU VRAM allocation";
        const vpct = Math.min(100, Math.round((p.est_vram_bytes / p.vram_budget_bytes) * 100));
        $("planVramFill").style.width = `${vpct}%`;
        $("planVramFrac").textContent = `${fmtBytes(p.est_vram_bytes)} / ${fmtBytes(p.vram_budget_bytes)} (${vpct}%)`;
      } else {
        $("planVramBlock").hidden = true;
      }

      const sp = p.sampling || {};
      $("planSampling").textContent =
        `Sampling preset: ${sp.family || "default"} — temp ${sp.temperature}, top_p ${sp.top_p}, top_k ${sp.top_k}, min_p ${sp.min_p}` +
        (sp.presence_penalty ? `, presence_penalty ${sp.presence_penalty}` : "") +
        ` · template: ${p.jinja ? "embedded (--jinja)" : (p.chat_template || "default")}`;

      $("planAlerts").innerHTML = (p.warnings || [])
        .map((w) => `<div class="alert alert-warn">${esc(w)}</div>`)
        .join("");
    } catch (e) {
      $("planEmpty").hidden = true;
      $("planResult").hidden = true;
      $("planError").hidden = false;
      $("planError").textContent = e.message;
      $("planLoadBtn").disabled = true;
    }
  }

  function buildPlannerCli() {
    const model = $("planModel").value || "<model>";
    const o = gatherPlannerOptions();
    const parts = ["simpler run", model];
    if (o.max_ram) parts.push(`--max-ram ${o.max_ram}`);
    if (o.kv_cache !== "auto") parts.push(`--kv-cache ${o.kv_cache}`);
    if (o.flash_attn !== "auto") parts.push(`--flash-attn ${o.flash_attn}`);
    if (o.ctx_size > 0) parts.push(`--ctx ${o.ctx_size}`);
    if (o.gpu_layers >= 0) parts.push(`--gpu-layers ${o.gpu_layers}`);
    if (!o.strict_ram) parts.push("--allow-mmap-overflow");
    if (!o.mmap) parts.push("--no-mmap");
    return parts.join(" ");
  }

  // --- Chat management ---
  function getActiveChat() {
    return state.chats.find((c) => c.id === state.activeChatId) || null;
  }

  function createChat(title = "New chat") {
    const chat = {
      id: `${Date.now()}-${Math.random().toString(36).slice(2, 7)}`,
      title,
      model: state.selectedModel,
      messages: [],
      updatedAt: Date.now(),
    };
    state.chats.unshift(chat);
    state.activeChatId = chat.id;
    saveChats();
    renderChatList();
    renderMessages();
    return chat;
  }

  function renderChatList() {
    const list = $("chatList");
    if (state.chats.length === 0) {
      list.innerHTML = `<div class="chat-list-empty">No conversations yet.</div>`;
      return;
    }
    list.innerHTML = state.chats
      .map((c) => `<div class="chat-item${c.id === state.activeChatId ? " active" : ""}" data-chat="${esc(c.id)}" role="listitem">
        <span class="chat-item-title">${esc(c.title)}</span>
        <button class="chat-item-del" data-del-chat="${esc(c.id)}" type="button" aria-label="Delete chat">
          <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round"><path d="M18 6 6 18M6 6l12 12"/></svg>
        </button>
      </div>`)
      .join("");
  }

  function updateEmptyState() {
    const chat = getActiveChat();
    const hasMsgs = chat && chat.messages.length > 0;
    $("emptyState").hidden = hasMsgs;
    $("messagesList").hidden = !hasMsgs;
    const noModels = state.models.length === 0;
    $("emptyNoModels").hidden = !noModels;
    $("starterPrompts").hidden = noModels;
    if (noModels) {
      $("emptySubtitle").textContent = "Pull a GGUF model from Hugging Face to start chatting completely offline.";
    } else if (state.system?.hardware) {
      const hw = state.system.hardware;
      $("emptySubtitle").textContent =
        `${hw.ram_available} RAM available · ${hw.cpu_cores} physical core${hw.cpu_cores === 1 ? "" : "s"} · automatic context sizing and idle unloading.`;
    }
  }

  function renderAssistantBody(msg) {
    if (msg.error) return `<div class="msg-error">${esc(msg.error)}</div>`;
    const { think, body } = splitReasoning(msg.content, msg.reasoning);
    let out = "";
    if (think) {
      out += `<details class="think-block"${msg.streaming && !body ? " open" : ""}>` +
        `<summary>${msg.streaming && !body ? "Thinking…" : "Reasoning"}</summary>` +
        `<div class="think-body">${esc(think)}</div></details>`;
    }
    out += `<div class="msg-content">${renderMarkdown(body)}${msg.streaming ? '<span class="streaming-cursor"></span>' : ""}</div>`;
    return out;
  }

  function renderMessages() {
    updateEmptyState();
    const chat = getActiveChat();
    const list = $("messagesList");
    if (!chat || chat.messages.length === 0) {
      list.innerHTML = "";
      return;
    }
    list.innerHTML = chat.messages
      .map((m, idx) => {
        if (m.role === "user") {
          return `<div class="msg msg-user"><div class="msg-bubble">${esc(m.content)}</div></div>`;
        }
        const meta = m.meta ? `<span class="mono">${esc(m.meta)}</span>` : "";
        const isLast = idx === chat.messages.length - 1;
        const actions = m.streaming ? "" : `<div class="msg-actions">
          <button class="btn-link" data-copy-msg="${idx}" type="button">Copy</button>
          ${isLast ? `<button class="btn-link" data-regen type="button">Regenerate</button>` : ""}
        </div>`;
        return `<div class="msg msg-assistant" data-msg-idx="${idx}">
          <div class="msg-role">${esc(m.model || state.selectedModel || "Assistant")}</div>
          <div class="msg-body">${renderAssistantBody(m)}</div>
          <div class="msg-footer">${meta}${actions}</div>
        </div>`;
      })
      .join("");
    scrollChatBottom();
  }

  function scrollChatBottom() {
    const el = $("messagesScroll");
    el.scrollTop = el.scrollHeight;
  }

  function setStreamingUi(active) {
    state.streaming = active;
    $("sendBtn").hidden = active;
    $("stopGenBtn").hidden = !active;
    $("promptInput").disabled = false;
  }

  async function sendPrompt(text) {
    const prompt = text.trim();
    if (!prompt || state.streaming) return;
    if (!state.selectedModel) {
      toast("Install or select a model first.", "warn");
      setView("models");
      return;
    }

    let chat = getActiveChat();
    if (!chat) chat = createChat(prompt.slice(0, 48));
    if (chat.messages.length === 0) {
      chat.title = prompt.length > 48 ? prompt.slice(0, 48) + "…" : prompt;
    }
    chat.model = state.selectedModel;
    chat.updatedAt = Date.now();
    chat.messages.push({ role: "user", content: prompt });
    renderChatList();
    await streamAssistantReply(chat);
  }

  async function streamAssistantReply(chat) {
    const apiMessages = [];
    if (state.settings.systemPrompt.trim()) {
      apiMessages.push({ role: "system", content: state.settings.systemPrompt.trim() });
    }
    for (const m of chat.messages) {
      if ((m.role === "user" || m.role === "assistant") && !m.error) {
        apiMessages.push({ role: m.role, content: m.content });
      }
    }

    const assistantMsg = {
      role: "assistant",
      model: state.selectedModel,
      content: "",
      reasoning: "",
      streaming: true,
      meta: "",
    };
    chat.messages.push(assistantMsg);
    renderMessages();
    setStreamingUi(true);

    const alreadyLoaded = state.active && state.active.name === state.selectedModel;
    const payload = {
      model: state.selectedModel,
      messages: apiMessages,
      stream: true,
      simpler: alreadyLoaded
        ? { keep_alive: state.settings.keepAlive || "5m" }
        : currentRuntimeOptions(),
    };
    if (state.settings.temperature !== null) payload.temperature = state.settings.temperature;
    if (state.settings.topP !== null) payload.top_p = state.settings.topP;

    const ctrl = new AbortController();
    state.abortCtrl = ctrl;
    const t0 = performance.now();
    let completionTokens = 0;

    const updateLiveNode = () => {
      const idx = chat.messages.length - 1;
      const node = $("messagesList").querySelector(`.msg[data-msg-idx="${idx}"] .msg-body`);
      if (node) {
        node.innerHTML = renderAssistantBody(assistantMsg);
        scrollChatBottom();
      }
    };

    try {
      const res = await fetch("/v1/chat/completions", {
        method: "POST",
        headers: { "Content-Type": "application/json", Accept: "text/event-stream" },
        body: JSON.stringify(payload),
        signal: ctrl.signal,
      });

      if (!res.ok) {
        let msg = `HTTP ${res.status}`;
        try {
          const j = await res.json();
          if (j?.error?.message) msg = j.error.message;
        } catch { /* ignore */ }
        throw new Error(msg);
      }

      const reader = res.body.getReader();
      const decoder = new TextDecoder();
      let buf = "";

      while (true) {
        const { value, done } = await reader.read();
        if (done) break;
        buf += decoder.decode(value, { stream: true });
        let nl;
        while ((nl = buf.indexOf("\n")) !== -1) {
          const line = buf.slice(0, nl).replace(/\r$/, "");
          buf = buf.slice(nl + 1);
          if (!line.startsWith("data:")) continue;
          const raw = line.slice(5).trim();
          if (!raw || raw === "[DONE]") continue;
          try {
            const ev = JSON.parse(raw);
            const delta = ev.choices?.[0]?.delta || {};
            if (delta.reasoning_content) assistantMsg.reasoning += delta.reasoning_content;
            if (delta.content) assistantMsg.content += delta.content;
            if (ev.usage?.completion_tokens) completionTokens = ev.usage.completion_tokens;
            updateLiveNode();
          } catch { /* partial/comment event */ }
        }
      }
    } catch (e) {
      if (e.name !== "AbortError") {
        assistantMsg.error = e.message;
      }
    } finally {
      const sec = (performance.now() - t0) / 1000;
      assistantMsg.streaming = false;
      if (!assistantMsg.error) {
        const parts = [`${sec.toFixed(1)}s`];
        if (completionTokens > 0) {
          parts.push(`${completionTokens} tok`);
          parts.push(`${(completionTokens / Math.max(sec, 0.05)).toFixed(1)} tok/s`);
        } else if (assistantMsg.content.length > 0) {
          parts.push(`${assistantMsg.content.length} chars`);
        }
        assistantMsg.meta = parts.join(" · ");
      }
      state.abortCtrl = null;
      setStreamingUi(false);
      saveChats();
      renderMessages();
      refreshPs();
    }
  }

  // --- Controls sync ---
  function syncControlsFromState() {
    const s = state.settings;
    $("ctrlSystem").value = s.systemPrompt;
    if (s.temperature === null) {
      $("ctrlTempVal").textContent = "auto";
    } else {
      $("ctrlTemp").value = String(s.temperature);
      $("ctrlTempVal").textContent = s.temperature.toFixed(2);
    }
    if (s.topP === null) {
      $("ctrlTopPVal").textContent = "auto";
    } else {
      $("ctrlTopP").value = String(s.topP);
      $("ctrlTopPVal").textContent = s.topP.toFixed(2);
    }
    $("ctrlMaxRam").value = s.maxRam;
    $("ctrlKv").value = s.kvCache;
    $("ctrlFa").value = s.flashAttn;
    $("ctrlKeepAlive").value = s.keepAlive;
    $("ctrlStrictRam").checked = s.strictRam;
  }

  // --- Event wiring ---
  function bindEvents() {
    document.querySelectorAll(".nav-item").forEach((btn) => {
      btn.addEventListener("click", () => setView(btn.dataset.view));
    });

    $("newChatBtn").addEventListener("click", () => {
      setView("chat");
      state.activeChatId = null;
      renderChatList();
      renderMessages();
      $("promptInput").focus();
    });

    $("goModelsBtn").addEventListener("click", () => setView("models"));
    $("menuBtn").addEventListener("click", openSidebar);
    $("sidebarBackdrop").addEventListener("click", closeSidebar);

    $("themeToggleBtn").addEventListener("click", () => {
      const next = document.documentElement.dataset.theme === "light" ? "dark" : "light";
      applyTheme(next, true);
    });

    const toggleDrawer = (force) => {
      const d = $("controlsDrawer");
      const open = force !== undefined ? force : d.hidden;
      d.hidden = !open;
      $("controlsToggleBtn").classList.toggle("active", open);
      $("controlsToggleBtn").setAttribute("aria-expanded", String(open));
    };
    $("controlsToggleBtn").addEventListener("click", () => toggleDrawer());
    $("closeControlsBtn").addEventListener("click", () => toggleDrawer(false));

    $("modelSelect").addEventListener("change", (e) => {
      state.selectedModel = e.target.value;
      updateTopModelBar();
    });
    $("topLoadBtn").addEventListener("click", () => loadModel(state.selectedModel));
    $("quickUnloadBtn").addEventListener("click", unloadModel);

    // Chat list & deletion
    $("chatList").addEventListener("click", (e) => {
      const del = e.target.closest("[data-del-chat]");
      if (del) {
        const id = del.dataset.delChat;
        state.chats = state.chats.filter((c) => c.id !== id);
        if (state.activeChatId === id) state.activeChatId = state.chats[0]?.id || null;
        saveChats();
        renderChatList();
        renderMessages();
        return;
      }
      const item = e.target.closest("[data-chat]");
      if (item) {
        state.activeChatId = item.dataset.chat;
        const c = getActiveChat();
        if (c?.model && state.models.some((m) => m.name === c.model)) {
          state.selectedModel = c.model;
          updateTopModelBar();
        }
        setView("chat");
        renderChatList();
        renderMessages();
      }
    });

    // Starter prompts
    $("starterPrompts").addEventListener("click", (e) => {
      const chip = e.target.closest("[data-prompt]");
      if (chip) sendPrompt(chip.dataset.prompt);
    });

    // Composer
    const input = $("promptInput");
    const autoResize = () => {
      input.style.height = "auto";
      input.style.height = Math.min(input.scrollHeight, 200) + "px";
    };
    input.addEventListener("input", autoResize);
    input.addEventListener("keydown", (e) => {
      if (e.key === "Enter" && !e.shiftKey) {
        e.preventDefault();
        $("composerForm").requestSubmit();
      }
    });
    $("composerForm").addEventListener("submit", (e) => {
      e.preventDefault();
      const val = input.value;
      if (!val.trim()) return;
      input.value = "";
      autoResize();
      sendPrompt(val);
    });
    $("stopGenBtn").addEventListener("click", () => {
      if (state.abortCtrl) state.abortCtrl.abort();
    });

    // Message actions (copy code, copy msg, regenerate)
    $("messagesList").addEventListener("click", (e) => {
      const codeBtn = e.target.closest(".copy-code-btn");
      if (codeBtn) {
        copyText(decodeURIComponent(codeBtn.dataset.code), "Code copied");
        return;
      }
      const copyBtn = e.target.closest("[data-copy-msg]");
      if (copyBtn) {
        const chat = getActiveChat();
        const m = chat?.messages[Number(copyBtn.dataset.copyMsg)];
        if (m) copyText(m.content, "Message copied");
        return;
      }
      if (e.target.closest("[data-regen]") && !state.streaming) {
        const chat = getActiveChat();
        if (!chat || chat.messages.length < 2) return;
        if (chat.messages[chat.messages.length - 1].role === "assistant") {
          chat.messages.pop();
        }
        streamAssistantReply(chat);
      }
    });

    // Controls drawer inputs
    $("ctrlSystem").addEventListener("input", (e) => { state.settings.systemPrompt = e.target.value; saveSettings(); });
    $("ctrlTemp").addEventListener("input", (e) => {
      state.settings.temperature = Number(e.target.value);
      $("ctrlTempVal").textContent = state.settings.temperature.toFixed(2);
      saveSettings();
    });
    $("ctrlTempReset").addEventListener("click", () => {
      state.settings.temperature = null;
      $("ctrlTempVal").textContent = "auto";
      saveSettings();
    });
    $("ctrlTopP").addEventListener("input", (e) => {
      state.settings.topP = Number(e.target.value);
      $("ctrlTopPVal").textContent = state.settings.topP.toFixed(2);
      saveSettings();
    });
    $("ctrlTopPReset").addEventListener("click", () => {
      state.settings.topP = null;
      $("ctrlTopPVal").textContent = "auto";
      saveSettings();
    });
    $("ctrlMaxRam").addEventListener("input", (e) => { state.settings.maxRam = e.target.value; saveSettings(); });
    $("ctrlKv").addEventListener("change", (e) => { state.settings.kvCache = e.target.value; saveSettings(); });
    $("ctrlFa").addEventListener("change", (e) => { state.settings.flashAttn = e.target.value; saveSettings(); });
    $("ctrlKeepAlive").addEventListener("change", (e) => { state.settings.keepAlive = e.target.value; saveSettings(); });
    $("ctrlStrictRam").addEventListener("change", (e) => { state.settings.strictRam = e.target.checked; saveSettings(); });
    $("ctrlApplyBtn").addEventListener("click", () => loadModel(state.selectedModel, currentRuntimeOptions(), true));

    // Models view
    $("pullForm").addEventListener("submit", (e) => {
      e.preventDefault();
      startPull($("pullSpec").value, $("pullName").value);
    });
    $("refreshModelsBtn").addEventListener("click", refreshModels);
    $("aliasSearch").addEventListener("input", renderAliasGrid);
    $("aliasGrid").addEventListener("click", (e) => {
      const btn = e.target.closest("[data-pull]");
      if (btn) startPull(btn.dataset.pull);
    });
    $("installedTbody").addEventListener("click", async (e) => {
      const btn = e.target.closest("[data-act]");
      if (!btn) return;
      const act = btn.dataset.act;
      const model = btn.dataset.model;
      if (act === "chat") {
        state.selectedModel = model;
        setView("chat");
        updateTopModelBar();
        $("promptInput").focus();
      } else if (act === "plan") {
        $("planModel").value = model;
        setView("memory");
      } else if (act === "load") {
        await loadModel(model);
      } else if (act === "unload") {
        await unloadModel();
      } else if (act === "rm") {
        if (btn.dataset.confirm !== "1") {
          btn.dataset.confirm = "1";
          btn.textContent = "Confirm?";
          btn.classList.add("btn-danger");
          btn.classList.remove("btn-ghost");
          setTimeout(() => {
            if (btn.isConnected && btn.dataset.confirm === "1") {
              btn.dataset.confirm = "";
              btn.textContent = "Remove";
              btn.classList.remove("btn-danger");
              btn.classList.add("btn-ghost");
            }
          }, 3000);
          return;
        }
        try {
          await api("POST", "/api/rm", { model });
          toast(`Removed ${model}`);
          await refreshModels();
          await refreshPs();
        } catch (err) {
          toast(err.message, "error");
        }
      }
    });

    // Planner view
    $("planRamSlider").addEventListener("input", (e) => {
      const v = Number(e.target.value);
      const label = `${v}GB`;
      $("planRamInput").value = label;
      $("planRamReadout").textContent = label;
      schedulePlan();
    });
    $("planRamInput").addEventListener("input", (e) => {
      const val = e.target.value.trim();
      $("planRamReadout").textContent = val || "auto";
      schedulePlan();
    });
    ["planModel", "planKv", "planFa", "planCtx", "planNgl", "planStrict", "planMmap"].forEach((id) => {
      $(id).addEventListener("change", () => schedulePlan(0));
      if (id === "planNgl") $(id).addEventListener("input", () => schedulePlan());
    });
    $("planCopyCliBtn").addEventListener("click", () => copyText(buildPlannerCli(), "CLI command copied"));
    $("planLoadBtn").addEventListener("click", async () => {
      const model = $("planModel").value;
      if (!model) return;
      const opts = gatherPlannerOptions();
      // Sync drawer settings so subsequent chat requests reuse the chosen plan.
      state.settings.maxRam = opts.max_ram || "";
      state.settings.kvCache = opts.kv_cache;
      state.settings.flashAttn = opts.flash_attn;
      state.settings.strictRam = opts.strict_ram;
      saveSettings();
      syncControlsFromState();
      if (await loadModel(model, opts, true)) {
        setView("chat");
      }
    });
    $("refreshSysBtn").addEventListener("click", refreshSystem);
    $("refreshLogsBtn").addEventListener("click", refreshLogs);
    $("copyLogsBtn").addEventListener("click", () => copyText($("logsPre").textContent, "Logs copied"));

    document.addEventListener("keydown", (e) => {
      if (e.key === "Escape") {
        closeSidebar();
        if (!$("controlsDrawer").hidden) toggleDrawer(false);
      }
    });

    document.addEventListener("visibilitychange", () => {
      if (!document.hidden) refreshPs();
    });
  }

  // --- Bootstrap ---
  async function init() {
    loadLocalState();
    syncControlsFromState();
    renderChatList();
    renderMessages();
    bindEvents();
    await Promise.all([refreshSystem(), refreshModels(), refreshAliases(), refreshPs()]);
    pollPullStatus();
    setInterval(refreshPs, 2500);
  }

  document.addEventListener("DOMContentLoaded", init);
})();
