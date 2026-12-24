  let lastKnownC3Ip = '';
  // ---------- device status (current IP/SSID, reported by the firmware) ----------
  // Added because mDNS's roomlogger.local turned out to be unreliable
  // across Android versions -- this reads status.json off the same RTDB
  // host instead, which the firmware writes on every (re)connect.
  //
  // Fire-and-forget from fetchReadings()'s perspective -- a failed status
  // fetch must never disturb the Graphs tab. On the Dashboard tab, though,
  // this IS the whole point, so (v2.20.0) failures are surfaced there via
  // dash-msg instead of swallowed silently the way this used to be.
  // status.ip now backs ten links -- every GET-able page the firmware
  // serves. v2.20.0 added /power-saving, /power-presets, /terminal,
  // /health, and the root index alongside the original five (/update,
  // /sync-code, /wifi, /credentials, /firebase). The two POST-only action
  // routes (/wifi/remove, /filesystem/format) are deliberately left off,
  // same as the firmware's own "/" index doesn't link them either --
  // they're not pages, just endpoints those pages' own forms submit to.
  const DEVICE_PAGES = [
    ['', 'Home', 'Index of every page this device serves'],
    ['wifi', 'WiFi Networks', 'Saved networks, static IP, open-network fallback'],
    ['firebase', 'Firebase', 'Realtime Database host and auth token'],
    ['credentials', 'Dashboard Login', 'Username/password for these admin pages'],
    ['power-saving', 'Power Saving', 'Switch between Normal, Low, Medium, and High power modes'],
    ['update', 'OTA Update', 'Flash compiled .bin from URL or manual upload'],
    ['health', 'Device Health', 'Firebase, RTC, DHT22, and active power mode status'],
    ['espnow', 'ESP-NOW Hub', 'Pair C3 Super Mini, Blue LED, Pin Test & ESP-NOW OTA'],
  ];

  function isSafeHostOrIp(v){
    return typeof v === 'string' && /^[0-9a-zA-Z.:-]+$/.test(v);
  }


  const C3_DEVICE_PAGES = [
    ['', 'C3 Home & Controls', 'Live status, Blue LED toggle & 3.3V multimeter pin tester'],
    ['wifi', 'C3 Wi-Fi Settings', 'View, add & remove saved Wi-Fi networks on the C3'],
    ['update', 'C3 Direct .bin Upload', 'Upload .bin directly or flash HTTPS URL (no Hub needed)'],
    ['oled', 'C3 OLED Display', 'Type words, change text size (1x-6x) & scroll right-to-left on 0.96" SSD1306'],
    ['firebase', 'C3 Firebase & Auto-OTA', 'Firebase host, GitHub auto-update repo & power preset'],
  ];

  let lastC3Status = null;
  let lastC3GithubVer = null;
  let c3OtaPollTimer = null;
  let c3OtaTriggeredAt = 0;

  async function fetchC3GithubVersion(){
    const repo = (lastC3Status && lastC3Status.ghRepo) || 'metro-pencil/Fetch';
    const branch = (lastC3Status && lastC3Status.ghBranch) || 'main';
    try {
      const r = await fetch('https://raw.githubusercontent.com/' + repo + '/' + branch + '/firmware/c3_version.json?_=' + Date.now(), { cache: 'no-store' });
      if (r.ok) lastC3GithubVer = await r.json();
    } catch(e){}
  }

  function renderC3StatusUi(c3){
    lastC3Status = c3 || lastC3Status;
    const headPill = document.getElementById('c3-head-pill');
    const summary  = document.getElementById('c3-summary-meta');
    const verPill  = document.getElementById('c3-ver-pill');
    const otaBar   = document.getElementById('c3-ota-bar');
    const otaText  = document.getElementById('c3-ota-text');
    const links    = document.getElementById('c3-dash-links');
    const hint     = document.getElementById('c3-links-hint');
    if (!headPill || !summary || !links) return;

    const ghBld = lastC3GithubVer ? Number(lastC3GithubVer.build || 0) : 0;
    const ghVer = lastC3GithubVer ? String(lastC3GithubVer.version || '') : '';

    if (!c3 || !isSafeHostOrIp(c3.ip) || c3.ip === '0.0.0.0'){
      headPill.textContent = 'Offline';
      headPill.className = 'status-pill warn';
      summary.innerHTML = 'No <code>/c3Status.json</code> published yet — once your C3 connects to Wi-Fi (v2.0.0+), its live URL, version, and upload progress appear here automatically.';
      if (verPill) verPill.textContent = ghBld ? ('GitHub Latest: v' + ghVer + ' #' + ghBld) : 'Waiting for C3…';
      links.innerHTML = '<div class="ota-meta" style="padding:8px 2px;">Waiting for C3 Wi-Fi IP — direct local links appear here once online.</div>';
      return;
    }

    const lastSeenSec = Number(c3.lastSeen || 0);
    const ageMs = lastSeenSec > 1e9 ? Math.max(0, Date.now() - lastSeenSec * 1000) : Infinity;
    const online = ageMs <= 3 * 60 * 1000;
    if (c3 && c3.ip) lastKnownC3Ip = String(c3.ip).trim();
    headPill.textContent = online ? 'ONLINE' : 'OFFLINE';
    headPill.className = 'status-pill ' + (online ? 'ok' : 'err');

    const curBld = Number(c3.fwBuild || 0);
    const curVer = c3.fwVersion ? ('v' + c3.fwVersion + (curBld ? (' #' + curBld) : '')) : 'unknown';
    const seenStr = (lastSeenSec > 1e9 && typeof timeAgo === 'function') ? (' · seen ' + timeAgo(ageMs)) : '';
    summary.innerHTML =
      '<b>' + escapeHtml(curVer) + '</b> · ' +
      '<a href="http://' + encodeURI(c3.ip) + '/" target="_blank" rel="noopener" style="color:var(--accent);text-decoration:underline;font-weight:600;">http://' + escapeHtml(c3.ip) + '/</a>' +
      (c3.ssid ? (' · ' + escapeHtml(c3.ssid)) : '') +
      (typeof c3.rssi === 'number' ? (' (' + c3.rssi + ' dBm)') : '') +
      escapeHtml(seenStr);

    if (verPill){
      if (ghBld > 0 && curBld > 0){
        if (ghBld > curBld){
          verPill.innerHTML = '<span class="status-pill warn">Update ready: v' + escapeHtml(ghVer) + ' #' + ghBld + '</span>';
        } else {
          verPill.innerHTML = '<span class="status-pill ok">Up to date (#' + curBld + ')</span>';
        }
      } else {
        verPill.textContent = 'Running ' + curVer;
      }
    }

    const st = String(c3.otaState || 'idle');
    const pct = Math.max(0, Math.min(100, Number(c3.otaPct || 0)));
    const activeOta = (st === 'checking' || st === 'downloading' || st === 'flashing');
    if (otaBar){
      otaBar.style.width = (st === 'ok' ? 100 : pct) + '%';
      otaBar.style.background = st === 'error' ? 'var(--err,#f87171)' : (st === 'ok' ? 'var(--ok,#34d399)' : 'var(--accent)');
    }
    if (otaText){
      otaText.textContent = c3.otaMsg || (activeOta ? ('OTA ' + st + ' (' + pct + '%)…') : 'Idle — C3 checks GitHub automatically over Wi-Fi every 10 min.');
    }
    const inGrace = (Date.now() - c3OtaTriggeredAt) < 30000;
    if ((activeOta || inGrace) && !c3OtaPollTimer){
      c3OtaPollTimer = setInterval(fetchC3Status, 3000);
    } else if (!activeOta && !inGrace && c3OtaPollTimer){
      clearInterval(c3OtaPollTimer);
      c3OtaPollTimer = null;
    }

    if (hint) hint.textContent = 'Direct links to ' + (c3.name || 'ESP32-C3 Super Mini') + ' (' + c3.ip + '):';
    const tiles = C3_DEVICE_PAGES.map(function(p){
      return '<a class="link-tile" href="http://' + encodeURI(c3.ip) + '/' + p[0] + '" target="_blank" rel="noopener">' +
        '<div class="link-tile-name">' + escapeHtml(p[1]) + '</div>' +
        '<div class="link-tile-desc">' + escapeHtml(p[2]) + '</div>' +
        '</a>';
    });

    links.innerHTML = tiles.join('');
  }

  let lastC3GhFetchAt = 0;
  async function fetchC3Status(){
    const host = getHost();
    if (!host) return;
    const needGh = (!lastC3GithubVer || (Date.now() - lastC3GhFetchAt) >= 15000);
    if (needGh) lastC3GhFetchAt = Date.now();
    try {
      const [res] = await Promise.all([
        fetch(appendAuthParam('https://' + host + '/c3Status.json'), { cache: 'no-store' }),
        needGh ? fetchC3GithubVersion() : Promise.resolve()
      ]);
      if (!res.ok) { renderC3StatusUi(null); return; }
      const c3 = await res.json();
      renderC3StatusUi(c3);
    } catch(e){}
  }

  window.refreshC3Section = async function(){
    await fetchC3GithubVersion();
    await fetchC3Status();
    if (typeof showToast === 'function') showToast('Refreshed ESP32-C3 Super Mini status');
  };

  window.triggerC3DirectOta = async function(){
    const host = getHost();
    if (!host){ if (typeof showToast === 'function') showToast('Configure Firebase host first'); return; }
    await fetchC3GithubVersion();
    const repo = (lastC3Status && lastC3Status.ghRepo) || 'metro-pencil/Fetch';
    const targetBuild = lastC3GithubVer ? Number(lastC3GithubVer.build || 0) : 0;
    const version = lastC3GithubVer ? String(lastC3GithubVer.version || '') : '';
    const url = 'https://raw.githubusercontent.com/' + repo + '/main/firmware/c3_latest.bin?_=' + Date.now();
    const payload = { id: 'c3_direct_' + Date.now(), action: 'c3OtaUrl', url, targetBuild, version, force: true, source: 'dashboard_c3_direct', ts: Date.now() };
    const otaBar = document.getElementById('c3-ota-bar');
    const otaText = document.getElementById('c3-ota-text');
    c3OtaTriggeredAt = Date.now();
    if (otaBar) otaBar.style.width = '10%';
    if (otaText) otaText.textContent = 'Command sent to /c3Cmd.json — waiting for C3 to pull from GitHub (up to 15s)…';
    try {
      const r = await fetch(appendAuthParam('https://' + host + '/c3Cmd.json'), {
        method: 'PUT',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify(payload)
      });
      if (r.ok){
        if (typeof showToast === 'function') showToast('Direct Wi-Fi update queued for C3!');
        if (!c3OtaPollTimer) c3OtaPollTimer = setInterval(fetchC3Status, 3000);
      } else {
        if (otaText) otaText.textContent = 'Failed to queue update (HTTP ' + r.status + ')';
      }
    } catch(e){
      if (otaText) otaText.textContent = 'Error: ' + e.message;
    }
  };

  function renderDeviceLinks(ip){
    const safeIp = isSafeHostOrIp(ip) ? ip : '';
    if (!safeIp){
      document.getElementById('dash-links').innerHTML = '';
      return;
    }
    document.getElementById('dash-links').innerHTML = DEVICE_PAGES.map(function(p){
      return '<a class="link-tile" href="http://' + encodeURI(safeIp) + '/' + p[0] + '" target="_blank" rel="noopener">' +
        '<div class="link-tile-name">' + escapeHtml(p[1]) + '</div>' +
        '<div class="link-tile-desc">' + escapeHtml(p[2]) + '</div>' +
        '</a>';
    }).join('');
  }

  function renderStatusUi(){
    const status = lastFetchedStatus;
    if (typeof updateBatteryKpis === 'function' && typeof getValidSorted === 'function'){
      updateBatteryKpis(getValidSorted(), (status && status.battery) ? status.battery : null);
    }
    const dashMsg = document.getElementById('dash-msg');
    if (!status || !status.ip) return;

    const mode = (typeof status.powerMode === 'string' && status.powerMode)
      ? status.powerMode.toLowerCase()
      : (status.powerSavingActive ? 'low' : 'normal');
    lastKnownPowerMode = mode;

    // Use the freshest signal from EITHER status.lastSeen (45s heartbeat) OR
    // latestReadingEpoch (live DHT22 uploads). That way active uploads always
    // prove the board is ONLINE—even before flashing v3.2.0+ firmware—while a
    // genuinely dropped hotspot stops BOTH signals and flips to OFFLINE.
    const lastSeenSec = Number(status.lastSeen || 0);
    const heartbeatMs = lastSeenSec > 1e9 ? lastSeenSec * 1000 : 0;
    const readingMs   = (typeof latestReadingEpoch === 'number' && latestReadingEpoch > 1e12) ? latestReadingEpoch : 0;
    const bestSeenMs  = Math.max(heartbeatMs, readingMs);
    const ageMs       = bestSeenMs ? Math.max(0, Date.now() - bestSeenMs) : Infinity;

    const offlineWindowMs =
      mode === 'high'   ? 35 * 60 * 1000 :
      mode === 'medium' ?  7 * 60 * 1000 :
      mode === 'low'    ?  4 * 60 * 1000 :
                           2.5 * 60 * 1000;
    const validIp = isSafeHostOrIp(status.ip) && status.ip !== '0.0.0.0';
    const isOnline = validIp && status.internetOk !== false && (ageMs <= offlineWindowMs);
    const wasOffline = (lastDeviceOnline === false);
    lastDeviceOnline = isOnline;
    if (isOnline && (wasOffline || cmdQueue.some(j => j.stage === 'hold_offline'))){
      releaseHeldOfflineQueue();
    }

    const modeLabel = mode.charAt(0).toUpperCase() + mode.slice(1) + (mode === 'normal' ? '' : ' power save');
    const modeCls = mode === 'normal' ? 'ok' : 'warn';
    const fsBadge = (status.fsOk === false)
      ? '<span class="status-pill err">FS mount failed</span>'
      : '';

    document.getElementById('device-status-row').style.display = '';
    if (!isOnline){
      lastKnownDeviceIp = validIp ? status.ip : '';
      document.getElementById('device-status').innerHTML =
        '<span class="status-pill err" style="margin-left:0;">OFFLINE</span>' +
        (bestSeenMs
          ? ' · last seen ' + escapeHtml(timeAgo(ageMs)) + ' on <b>' + escapeHtml(status.ssid || 'unknown') + '</b>'
          : ' · waiting for first reading or heartbeat');
      if (validIp){
        renderDeviceLinks(status.ip);
        dashMsg.textContent = 'Device appears offline (last-known IP ' + status.ip + ' links remain available in Controls).';
      } else {
        renderDeviceLinks('');
        dashMsg.textContent = 'Device is currently offline.';
      }
      checkPendingCmdAck(status);
      renderCloudPanelsIfChanged(status);
      updateOtaButtons();
      updateHeroOverview();
      return;
    }

    document.getElementById('device-status').innerHTML =
      '<span class="status-pill ok" style="margin-left:0;margin-right:6px;">ONLINE</span>' +
      'On <b>' + escapeHtml(status.ssid || 'unknown') + '</b>, at <b>' + escapeHtml(status.ip) + '</b>' +
      '<span class="status-pill ' + modeCls + '">' + escapeHtml(modeLabel) + '</span>' +
      fsBadge +
      ' · active ' + escapeHtml(timeAgo(ageMs));
    lastKnownDeviceIp = status.ip;
    if (window._lastRenderedLinkIp !== status.ip){
      renderDeviceLinks(status.ip);
      window._lastRenderedLinkIp = status.ip;
    }
    checkPendingCmdAck(status);
    renderCloudPanelsIfChanged(status);
    updateOtaButtons();
    updateHeroOverview();
    dashMsg.textContent = '';
  }

  // ---------- Native Firebase Cloud Control Bridge (v3.9.2 — FIFO 4-Step Queue + Offline History) ----------
  const CMD_QUEUE_LS = 'rl_cmd_queue_v1';
  const CMD_HISTORY_LS = 'rl_cmd_history_v1';
  const CMD_HISTORY_MAX = 100;

  let cmdQueue = [];
  let cmdHistory = [];
  let activeCmdJob = null;
  let lastDeviceOnline = null; // null = unknown yet, true = online, false = offline
  let promptOfflineJobId = '';
  let cmdSeqCounter = 0;

  const SENSITIVE_PAYLOAD_KEYS = new Set(['password', 'pass', 'auth', 'token']);

  function sanitizePayloadForStorage(payload){
    if (!payload || typeof payload !== 'object') return {};
    const out = {};
    for (const [k, v] of Object.entries(payload)){
      if (SENSITIVE_PAYLOAD_KEYS.has(k) && v){
        out[k] = '•••••• (masked)';
      } else {
        out[k] = v;
      }
    }
    return out;
  }

  function formatPayloadTagsHtml(payload){
    if (!payload || typeof payload !== 'object') return '';
    const labels = {
      action: 'Action', mode: 'Mode', ssid: 'SSID', password: 'Password',
      ip: 'Static IP', gateway: 'Gateway', subnet: 'Subnet', dns: 'DNS',
      enabled: 'Enabled', startVolts: 'Start V', host: 'Host', auth: 'Auth Secret',
      clearAuth: 'Clear Auth', user: 'Username', pass: 'Password', url: 'OTA URL'
    };
    const tags = [];
    for (const [k, rawV] of Object.entries(payload)){
      if (rawV === '' || rawV === undefined || rawV === null) continue;
      const lbl = labels[k] || k;
      let val = String(rawV);
      if (SENSITIVE_PAYLOAD_KEYS.has(k)) val = '••••••';
      else if (k === 'enabled' || k === 'clearAuth') val = (val === '1' || val === 'true') ? 'ON' : 'OFF';
      else if (k === 'url' && val.length > 42) val = val.slice(0, 24) + '…' + val.slice(-16);
      tags.push('<span class="cmd-q-tag"><b>' + escapeHtml(lbl) + ':</b> ' + escapeHtml(val) + '</span>');
    }
    return tags.length ? ('<div class="cmd-q-payload">' + tags.join('') + '</div>') : '';
  }

  function statusPillForStage(stage){
    if (stage === 'cloud_queued') return '<span class="cmd-q-stpill hold">IN CLOUD · WAITING ESP</span>';
    if (stage === 'hold_offline') return '<span class="cmd-q-stpill hold">HOLD · ESP OFFLINE</span>';
    if (stage === 'queued')       return '<span class="cmd-q-stpill">QUEUED</span>';
    if (stage === 'sending')      return '<span class="cmd-q-stpill run">1/4 SENDING</span>';
    if (stage === 'sent')         return '<span class="cmd-q-stpill run">2/4 WAITING ESP</span>';
    if (stage === 'received')     return '<span class="cmd-q-stpill run">3/4 APPLYING</span>';
    if (stage === 'completed')    return '<span class="cmd-q-stpill ok">4/4 DONE</span>';
    if (stage === 'timeout')      return '<span class="cmd-q-stpill err">TIMED OUT</span>';
    if (stage === 'cancelled')    return '<span class="cmd-q-stpill">CANCELLED</span>';
    return '<span class="cmd-q-stpill err">FAILED</span>';
  }
  let pendingCmdId = '';
  let pendingCmdStartMs = 0;
  let pendingCmdLabel = '';
  let cmdPollTimer = null;
  let cmdClockTimer = null;
  let cmdAutoHideTimer = null;
  let cmdNextTimer = null;
  let activeCmdSlotKey = 'home-actions';

  function loadCmdQueueAndHistory(){
    try {
      const q = JSON.parse(localStorage.getItem(CMD_QUEUE_LS) || '[]');
      if (Array.isArray(q)) cmdQueue = q.filter(j => j && j.payload && j.id);
    } catch(e) { cmdQueue = []; }
    try {
      const h = JSON.parse(localStorage.getItem(CMD_HISTORY_LS) || '[]');
      if (Array.isArray(h)) cmdHistory = h.filter(j => j && j.id).slice(0, CMD_HISTORY_MAX);
    } catch(e) { cmdHistory = []; }
  }

  function persistCmdQueueAndHistory(){
    try { localStorage.setItem(CMD_QUEUE_LS, JSON.stringify(cmdQueue)); } catch(e) {}
    try { localStorage.setItem(CMD_HISTORY_LS, JSON.stringify(cmdHistory.slice(0, CMD_HISTORY_MAX))); } catch(e) {}
  }

  function cmdStepStatesForStage(stage){
    if (stage === 'cloud_queued') return ['done', 'active', '', ''];
    if (stage === 'hold_offline') return ['', '', '', ''];
    if (stage === 'queued')     return ['', '', '', ''];
    if (stage === 'sending')    return ['active', '', '', ''];
    if (stage === 'sent')       return ['done', 'active', '', ''];
    if (stage === 'received')   return ['done', 'done', 'active', ''];
    if (stage === 'completed')  return ['done', 'done', 'done', 'done'];
    if (stage === 'error')      return ['done', 'done', 'err', 'err'];
    if (stage === 'send_error') return ['err', '', '', ''];
    if (stage === 'timeout')    return ['done', 'err', '', ''];
    return ['', '', '', ''];
  }

  function renderCmdJobCardHtml(job, isLive){
    const st = cmdStepStatesForStage(job.stage);
    const stepLabels = ['1 Firebase', '2 ESP Got', '3 Applied', '4 Done'];
    const cardCls =
      (job.stage === 'hold_offline' || job.stage === 'cloud_queued') ? ' is-hold' :
      job.stage === 'completed' ? ' is-done' :
      (job.stage === 'error' || job.stage === 'send_error' || job.stage === 'timeout') ? ' is-err' :
      (isLive && job.stage !== 'queued') ? ' is-active' : '';
    const durStr = job.durationMs !== null && job.durationMs !== undefined
      ? ((job.durationMs / 1000).toFixed(1) + 's')
      : (job.startedAt ? (((Date.now() - job.startedAt) / 1000).toFixed(1) + 's') : (job.stage === 'cloud_queued' ? 'In Cloud' : (job.stage === 'hold_offline' ? 'On Hold' : 'Queued')));
    const whenStr = job.createdAt ? formatFull(job.createdAt, true) : '';
    const payloadHtml = formatPayloadTagsHtml(job.displayPayload || job.payload);
    let actBtns = '';
    if (job.stage === 'hold_offline'){
      actBtns = '<span style="display:inline-flex;gap:6px;">' +
        '<button type="button" class="btn-primary cmd-q-btn-sm" data-cmdq-act="cloud-queue" data-cmd-id="' + escapeHtml(job.id) + '">Queue in Cloud</button>' +
        '<button type="button" class="btn-ghost cmd-q-btn-sm" data-cmdq-act="cancel" data-cmd-id="' + escapeHtml(job.id) + '">Cancel</button>' +
      '</span>';
    } else if (job.stage === 'cloud_queued' || job.stage === 'queued'){
      actBtns = '<button type="button" class="btn-ghost cmd-q-btn-sm" data-cmdq-act="cancel" data-cmd-id="' + escapeHtml(job.id) + '">Cancel</button>';
    } else if (!isLive && !job.hasSensitive){
      actBtns = '<button type="button" class="btn-ghost cmd-q-btn-sm" data-cmdq-act="retry" data-cmd-id="' + escapeHtml(job.id) + '">Retry</button>';
    }

    return '<div class="cmd-q-item' + cardCls + '" data-cmd-job-id="' + escapeHtml(job.id) + '">' +
      '<div class="cmd-q-head">' +
        '<span>' + escapeHtml(job.label || (job.payload && job.payload.action) || 'Command') + '</span>' +
        statusPillForStage(job.stage) +
        '<span class="cmd-q-meta">' + escapeHtml(durStr) + (whenStr ? (' · ' + escapeHtml(whenStr)) : '') + '</span>' +
      '</div>' +
      payloadHtml +
      '<div class="cmd-q-steps">' +
        stepLabels.map((lbl, idx) => '<div class="cmd-q-step ' + st[idx] + '">' + lbl + '</div>').join('') +
      '</div>' +
      '<div class="cmd-q-foot">' +
        '<span class="cmd-q-foot-msg">' + escapeHtml(job.detail || job.stage) + '</span>' +
        actBtns +
      '</div>' +
    '</div>';
  }

  function renderCmdQueueSection(){
    const pill = document.getElementById('cmd-queue-pill');
    const cntEl = document.getElementById('cmd-history-count');
    const activeList = document.getElementById('cmd-active-queue-list');
    const histList = document.getElementById('cmd-history-list');
    const qBadge = document.getElementById('cmd-stepper-qbadge');

    const heldCount = cmdQueue.filter(j => j.stage === 'hold_offline' || j.stage === 'cloud_queued').length;
    const queuedCount = cmdQueue.length - heldCount;
    if (qBadge){
      if (cmdQueue.length > 0){
        qBadge.style.display = 'inline-flex';
        qBadge.textContent = heldCount > 0 ? (heldCount + ' held' + (queuedCount ? (' · ' + queuedCount + ' q') : '')) : ('+' + queuedCount + ' queued');
      } else {
        qBadge.style.display = 'none';
      }
    }

    if (pill){
      const parts = [];
      if (activeCmdJob) parts.push('1 Running');
      if (heldCount > 0) parts.push(heldCount + ' Held (Offline)');
      if (queuedCount > 0) parts.push(queuedCount + ' Queued');
      if (parts.length){
        pill.textContent = parts.join(' · ');
        pill.className = 'status-pill warn';
      } else {
        pill.textContent = 'Idle';
        pill.className = 'status-pill ok';
      }
    }
    if (cntEl){
      cntEl.textContent = cmdHistory.length + ' saved';
    }
    if (activeList){
      const liveItems = [];
      if (activeCmdJob) liveItems.push(renderCmdJobCardHtml(activeCmdJob, true));
      for (const qJob of cmdQueue) liveItems.push(renderCmdJobCardHtml(qJob, true));
      activeList.innerHTML = liveItems.length
        ? liveItems.join('')
        : '<div class="ota-meta" style="margin:0;">No active 4-step uploads. Tap the header above to view offline history.</div>';
    }
    if (histList){
      histList.innerHTML = cmdHistory.length
        ? cmdHistory.map(j => renderCmdJobCardHtml(j, false)).join('')
        : '<div class="ota-meta" style="margin:0;">No upload history recorded yet.</div>';
    }
  }

  function cancelQueuedCmd(id){
    const idx = cmdQueue.findIndex(j => j.id === id);
    if (idx < 0) return;
    const [removed] = cmdQueue.splice(idx, 1);
    const wasInCloud = (removed.stage === 'cloud_queued');
    if (wasInCloud){
      const host = getHost();
      if (host){
        fetch('https://' + host + '/cmdQueue/' + encodeURIComponent(removed.id) + '.json' + getFbAuthParam(), {
          method: 'DELETE', cache: 'no-store'
        }).then(r => { if (!r.ok) showToast('Cloud cancel HTTP ' + r.status); }).catch(() => {});
      }
    }
    removed.stage = 'cancelled';
    removed.detail = wasInCloud ? 'Cancelled & removed from Firebase Cloud Queue' : 'Cancelled before upload';
    removed.finishedAt = Date.now();
    removed.durationMs = 0;
    cmdHistory.unshift(removed);
    if (cmdHistory.length > CMD_HISTORY_MAX) cmdHistory.length = CMD_HISTORY_MAX;
    persistCmdQueueAndHistory();
    renderCmdQueueSection();
    showToast('Cancelled queued command');
  }

  function retryHistoryCmd(id){
    const item = cmdHistory.find(j => j.id === id);
    if (!item || !item.payload) return;
    sendCloudCommand(Object.assign({}, item.payload), item.label, item.slotKey);
  }

  function hideOfflineHoldPrompt(){
    promptOfflineJobId = '';
    const el = document.getElementById('cmd-offline-prompt');
    if (el) el.classList.remove('show');
  }

  function showOfflineHoldPrompt(job){
    if (!job) return;
    promptOfflineJobId = job.id;
    mountStepperIntoSlot(job.slotKey);
    pendingCmdLabel = job.label;
    pendingCmdStartMs = 0;
    updateCmdStepper('hold_offline', 'Waiting for ESP32 to reconnect — update is safely saved in your pending queue.');
    const el = document.getElementById('cmd-offline-prompt');
    const msg = document.getElementById('cmd-offline-prompt-msg');
    if (msg) msg.textContent = 'ESP32 is offline. Queue "' + job.label.replace(/…$/, '') + '" in Firebase Cloud so ESP32 auto-applies it on wake (even with this app closed)?';
    if (el) el.classList.add('show');
  }

  async function queueOfflineInCloud(id){
    const targetId = id || promptOfflineJobId;
    const job = cmdQueue.find(j => j.id === targetId);
    if (!job){ hideOfflineHoldPrompt(); return; }
    const host = getHost();
    if (!host){ showToast('Set Firebase RTDB host first'); return; }

    hideOfflineHoldPrompt();
    job.stage = 'sending';
    job.detail = 'Uploading to Firebase Cloud Queue (/cmdQueue)…';
    updateCmdStepper('sending', job.detail);
    renderCmdQueueSection();

    try {
      const body = Object.assign({ id: job.id }, job.payload);
      const url = 'https://' + host + '/cmdQueue/' + encodeURIComponent(job.id) + '.json' + getFbAuthParam();
      const res = await fetch(url, {
        method: 'PUT',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify(body),
        cache: 'no-store'
      });
      if (!res.ok) throw new Error('HTTP ' + res.status);

      job.stage = 'cloud_queued';
      job.detail = 'Saved in Firebase Cloud Queue — ESP32 will auto-apply when it comes online (you can close this app).';
      if (job.hasSensitive) job.payload = job.displayPayload; // mask after uploading to cloud
      persistCmdQueueAndHistory();
      updateCmdStepper('sent', job.detail);
      renderCmdQueueSection();
      showToast('Queued in Cloud — ESP32 will apply automatically on wake');
    } catch(err){
      job.stage = 'hold_offline';
      job.detail = 'Cloud queue upload failed (' + err.message + ') — still held locally.';
      persistCmdQueueAndHistory();
      updateCmdStepper('send_error', job.detail);
      renderCmdQueueSection();
    }
  }

  function holdOfflineCmdKeep(){
    queueOfflineInCloud();
  }

  // Reconcile cloud_queued jobs when ESP32 ACKs them or drains /cmdQueue in Firebase
  async function syncCloudQueueStatus(status){
    const cloudJobs = cmdQueue.filter(j => j.stage === 'cloud_queued');
    if (!cloudJobs.length) return;
    if (status && status.lastCmdId){
      const ackId = String(status.lastCmdId);
      const idx = cmdQueue.findIndex(j => j.stage === 'cloud_queued' && j.id === ackId);
      if (idx >= 0){
        const stg = String(status.lastCmdStage || 'completed');
        if (stg !== 'received'){
          const [doneJob] = cmdQueue.splice(idx, 1);
          doneJob.stage = (stg === 'error') ? 'error' : 'completed';
          doneJob.detail = (stg === 'error' ? 'ESP32 error: ' : 'Auto-applied by ESP32 on wake: ') + (status.lastCmdResult || 'Done');
          doneJob.finishedAt = Date.now();
          doneJob.durationMs = doneJob.createdAt ? Math.max(0, doneJob.finishedAt - doneJob.createdAt) : 0;
          cmdHistory.unshift(doneJob);
          if (cmdHistory.length > CMD_HISTORY_MAX) cmdHistory.length = CMD_HISTORY_MAX;
          persistCmdQueueAndHistory();
          renderCmdQueueSection();
          showToast('ESP32 applied queued update: ' + doneJob.label.replace(/…$/, ''));
        }
      }
    }
    // Also check if any older cloud_queued items were already drained from /cmdQueue.json while PWA was closed
    const host = getHost();
    if (!host || !lastDeviceOnline) return;
    try {
      const res = await fetch(appendAuthParam('https://' + host + '/cmdQueue.json?shallow=true'), { cache: 'no-store' });
      if (!res.ok) return;
      const keysObj = await res.json();
      const remaining = (keysObj && typeof keysObj === 'object') ? new Set(Object.keys(keysObj)) : new Set();
      let changed = false;
      for (let i = cmdQueue.length - 1; i >= 0; i--){
        const j = cmdQueue[i];
        if (j.stage === 'cloud_queued' && !remaining.has(j.id)){
          cmdQueue.splice(i, 1);
          j.stage = 'completed';
          j.detail = 'Drained & applied by ESP32 while app was away';
          j.finishedAt = Date.now();
          j.durationMs = j.createdAt ? Math.max(0, j.finishedAt - j.createdAt) : 0;
          cmdHistory.unshift(j);
          changed = true;
        }
      }
      if (changed){
        if (cmdHistory.length > CMD_HISTORY_MAX) cmdHistory.length = CMD_HISTORY_MAX;
        persistCmdQueueAndHistory();
        renderCmdQueueSection();
      }
    } catch(e) {}
  }

  function pushOfflineCmdNow(id){
    const targetId = id || promptOfflineJobId;
    hideOfflineHoldPrompt();
    const job = cmdQueue.find(j => j.id === targetId);
    if (job){
      job.stage = 'queued';
      job.detail = 'Forced push — uploading to Firebase…';
      persistCmdQueueAndHistory();
      renderCmdQueueSection();
      if (!activeCmdJob) processNextCmdQueue();
      else showToast('Moved to active upload queue');
    }
  }

  function cancelActiveOfflinePrompt(){
    const targetId = promptOfflineJobId;
    hideOfflineHoldPrompt();
    dismissCmdStepper();
    if (targetId) cancelQueuedCmd(targetId);
  }

  function releaseHeldOfflineQueue(){
    let released = 0;
    for (const j of cmdQueue){
      if (j.stage === 'hold_offline'){
        j.stage = 'queued';
        j.detail = 'ESP32 is back online — queued for immediate upload…';
        released++;
      }
    }
    if (released > 0){
      hideOfflineHoldPrompt();
      persistCmdQueueAndHistory();
      renderCmdQueueSection();
      showToast('ESP32 online — pushing ' + released + ' held update' + (released === 1 ? '' : 's') + '…');
      if (!activeCmdJob) processNextCmdQueue();
    }
  }

  function resumeCmdQueueNow(){
    let promoted = 0;
    for (const j of cmdQueue){
      if (j.stage === 'hold_offline'){
        j.stage = 'queued';
        j.detail = 'Manually released — queued for upload…';
        promoted++;
      }
    }
    if (promoted > 0){
      hideOfflineHoldPrompt();
      persistCmdQueueAndHistory();
      renderCmdQueueSection();
    }
    if (!activeCmdJob && cmdQueue.length > 0){
      processNextCmdQueue();
      showToast('Processing ' + cmdQueue.length + ' queued command(s)…');
    } else if (activeCmdJob){
      showToast('A command is already running');
    } else {
      showToast('Queue is empty');
    }
  }

  function exportCmdHistory(){
    const scrubJob = (j) => {
      if (!j || typeof j !== 'object') return j;
      const copy = Object.assign({}, j);
      if (copy.payload) copy.payload = sanitizePayloadForStorage(copy.payload);
      return copy;
    };
    const payload = {
      exportedAt: new Date().toISOString(),
      active: scrubJob(activeCmdJob),
      queue: (cmdQueue || []).map(scrubJob),
      history: (cmdHistory || []).map(scrubJob)
    };
    const blob = new Blob([JSON.stringify(payload, null, 2)], { type: 'application/json' });
    const a = document.createElement('a');
    a.href = URL.createObjectURL(blob);
    a.download = 'room-logger-command-history.json';
    a.click();
    setTimeout(() => URL.revokeObjectURL(a.href), 1000);
  }

  function clearCmdHistory(){
    if (!cmdHistory.length){ showToast('History is already empty'); return; }
    if (!confirm('Clear all ' + cmdHistory.length + ' saved offline upload history records?')) return;
    cmdHistory = [];
    persistCmdQueueAndHistory();
    renderCmdQueueSection();
    showToast('Upload history cleared');
  }

  // ---------- Per-Process Verification Profiles & Cloud-Learned ETA (/processTimings.json) ----------
  const PROC_TIMINGS_LS = 'rl_process_timings_v1';
  let processTimingsMap = {};
  try {
    const savedT = JSON.parse(localStorage.getItem(PROC_TIMINGS_LS) || '{}');
    if (savedT && typeof savedT === 'object') processTimingsMap = savedT;
  } catch(e) {}

  const PROCESS_SPECS = {
    refreshRollup:      { steps: ['Sent', 'ESP Got Order', 'Building Rollups', 'Rollups Ready'],    mode: 'ack_or_work',     defaultMs: 3800,  timeoutSec: 45 },
    matchUnindexed:     { steps: ['Sent', 'ESP Got Order', 'Matching Slopes', 'Baseline Ready'],    mode: 'ack_or_work',     defaultMs: 4000,  timeoutSec: 45 },
    runChaosTest:       { steps: ['Sent', 'ESP Got Order', 'Injecting Faults', 'Chaos Run Saved'],  mode: 'ack_or_work',     defaultMs: 4500,  timeoutSec: 50 },
    setChaosAuto:       { steps: ['Sent', 'ESP Got Order', 'Saving Chaos Mode', 'Synced'],          mode: 'ack',             defaultMs: 2500,  timeoutSec: 30 },
    recomputeAnalytics: { steps: ['Sent', 'ESP Got Order', 'Computing 7 Metrics', 'Analytics Ready'], mode: 'ack_or_work',     defaultMs: 3200,  timeoutSec: 40 },
    otaUrl:             { steps: ['Sent', 'Cloud Sync & DL', 'Flashing OTA', 'New Build Up'],         mode: 'ota_build',       defaultMs: 28000, timeoutSec: 140 },
    c3OtaUrl:           { steps: ['Sent', 'Hub Downloading', 'ESP-NOW Flash', 'C3 Updated'],           mode: 'ack_or_work',     defaultMs: 35000, timeoutSec: 160 },
    reboot:             { steps: ['Sent', 'ESP Got Order', 'Rebooting', 'Back Online'],               mode: 'reboot',          defaultMs: 9000,  timeoutSec: 45 },
    formatFs:           { steps: ['Sent', 'ESP Got Order', 'Formatting FS', 'Rebooted Clean'],        mode: 'reboot',          defaultMs: 10000, timeoutSec: 50 },
    setFirebaseConfig:  { steps: ['Sent', 'ESP Got Order', 'Saving Config', 'Switched Host'],         mode: 'accept_received', defaultMs: 4000,  timeoutSec: 25 },
    setPowerMode:       { steps: ['Sent', 'ESP Got Order', 'Switching Mode', 'Mode Active'],          mode: 'state',           defaultMs: 2500,  timeoutSec: 30 },
    addWifi:            { steps: ['Sent', 'ESP Got Order', 'Saving Wi-Fi', 'Saved in NVS'],           mode: 'state',           defaultMs: 2800,  timeoutSec: 30 },
    removeWifi:         { steps: ['Sent', 'ESP Got Order', 'Removing Wi-Fi', 'Removed'],              mode: 'state',           defaultMs: 2500,  timeoutSec: 30 },
    setPreferredWifi:   { steps: ['Sent', 'ESP Got Order', 'Setting Preferred', 'Preferred Set'],     mode: 'state',           defaultMs: 2500,  timeoutSec: 30 },
    setOpenFallback:    { steps: ['Sent', 'ESP Got Order', 'Saving Fallback', 'Updated'],             mode: 'ack',             defaultMs: 2500,  timeoutSec: 30 },
    setAdminCredentials:{ steps: ['Sent', 'ESP Got Order', 'Updating Login', 'Saved'],                mode: 'ack',             defaultMs: 2500,  timeoutSec: 30 },
    setBatteryTrack:    { steps: ['Sent', 'ESP Got Order', 'Toggling Tracker', 'State Synced'],       mode: 'state',           defaultMs: 2500,  timeoutSec: 30 },
    setTelemetry:       { steps: ['Sent', 'ESP Got Order', 'Toggling Tracker', 'State Synced'],       mode: 'state',           defaultMs: 2500,  timeoutSec: 30 },
    resetBatteryTrack:  { steps: ['Sent', 'ESP Got Order', 'Resetting Run', 'Counters Zeroed'],       mode: 'ack',             defaultMs: 2500,  timeoutSec: 30 },
    resetTelemetry:     { steps: ['Sent', 'ESP Got Order', 'Resetting Run', 'Counters Zeroed'],       mode: 'ack',             defaultMs: 2500,  timeoutSec: 30 },
    setStartVoltage:    { steps: ['Sent', 'ESP Got Order', 'Saving Voltage', 'Voltage Saved'],        mode: 'state',           defaultMs: 2500,  timeoutSec: 30 },
    setWifiTrack:       { steps: ['Sent', 'ESP Got Order', 'Toggling Wi-Fi Log', 'State Synced'],     mode: 'state',           defaultMs: 2500,  timeoutSec: 30 },
    resetWifiTrack:     { steps: ['Sent', 'ESP Got Order', 'Resetting Wi-Fi', 'Counters Zeroed'],     mode: 'ack',             defaultMs: 2500,  timeoutSec: 30 },
    refreshStatus:      { steps: ['Sent', 'ESP Got Order', 'Reading Health', 'Live Updated'],         mode: 'fresh_status',    defaultMs: 2200,  timeoutSec: 25 },
    geminiBrief:        { steps: ['Gather', 'Weather/AQI', 'Gemini Writing', 'Brief Saved'],          mode: 'client',          defaultMs: 3600,  timeoutSec: 30 }
  };

  function getProcessSpec(action){
    return PROCESS_SPECS[action] || { steps: ['Sent', 'ESP Got Order', 'Working', 'Verified'], mode: 'ack', defaultMs: 3000, timeoutSec: 35 };
  }

  function getProcessEtaInfo(action){
    const spec = getProcessSpec(action);
    const rec = processTimingsMap && processTimingsMap[action];
    if (rec && rec.ewmaMs > 0){
      return { ms: Number(rec.ewmaMs), samples: Number(rec.samples || 1), learned: true, lastMs: Number(rec.lastMs || rec.ewmaMs) };
    }
    return { ms: spec.defaultMs, samples: 0, learned: false, lastMs: spec.defaultMs };
  }

  function formatEtaShort(ms, learned){
    const s = (Math.max(100, Number(ms || 0)) / 1000).toFixed(1) + 's';
    return learned ? ('~' + s) : ('~' + s + ' est.');
  }

  function applyProcessStepperLabels(action){
    const spec = getProcessSpec(action);
    for (let i = 0; i < 4; i++){
      const el = document.getElementById('cstep-' + (i + 1));
      if (!el) continue;
      const spans = el.querySelectorAll('span');
      if (spans.length >= 2) spans[1].textContent = spec.steps[i] || '';
    }
  }

  function refreshAllProcessEtaBadges(){
    const syncBtn = document.getElementById('btn-ai-esp-sync');
    if (syncBtn && !syncBtn.disabled){
      const e = getProcessEtaInfo('refreshRollup');
      syncBtn.textContent = 'Sync on ESP32 (' + formatEtaShort(e.ms, e.learned) + ')';
    }
    const briefBtn = document.getElementById('btn-ai-refresh');
    if (briefBtn && !briefBtn.disabled){
      const e = getProcessEtaInfo('geminiBrief');
      briefBtn.textContent = 'Refresh Brief (' + formatEtaShort(e.ms, e.learned) + ')';
    }
  }

  async function fetchCloudProcessTimings(){
    const host = getHost();
    if (!host) return processTimingsMap;
    try {
      const res = await fetch(appendAuthParam('https://' + host + '/processTimings.json'), { cache: 'no-store' });
      if (!res.ok) return processTimingsMap;
      const obj = await res.json();
      if (obj && typeof obj === 'object'){
        processTimingsMap = Object.assign({}, processTimingsMap, obj);
        try { localStorage.setItem(PROC_TIMINGS_LS, JSON.stringify(processTimingsMap)); } catch(e) {}
        refreshAllProcessEtaBadges();
      }
    } catch(e) {}
    return processTimingsMap;
  }

  async function recordProcessTiming(action, durationMs){
    if (!action || !Number.isFinite(durationMs) || durationMs < 150 || durationMs > 180000) return;
    const prev = processTimingsMap[action];
    const samples = (prev && prev.samples ? Number(prev.samples) : 0) + 1;
    const ewmaMs = (prev && prev.ewmaMs > 0)
      ? Math.round(0.35 * durationMs + 0.65 * Number(prev.ewmaMs))
      : Math.round(durationMs);
    const entry = { ewmaMs, lastMs: Math.round(durationMs), samples, updatedAt: Date.now() };
    processTimingsMap[action] = entry;
    try { localStorage.setItem(PROC_TIMINGS_LS, JSON.stringify(processTimingsMap)); } catch(e) {}
    refreshAllProcessEtaBadges();
    const host = getHost();
    if (!host) return;
    try {
      await fetch('https://' + host + '/processTimings/' + encodeURIComponent(action) + '.json' + getFbAuthParam(), {
        method: 'PUT',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify(entry),
        cache: 'no-store'
      });
    } catch(e) {}
  }

  function verifyProcessByState(job, status){
    if (!job || !job.payload || !status) return null;
    const act = job.payload.action;
    const spec = getProcessSpec(act);
    const curBuild = Number(status.fwBuild || (status.storage && status.storage.fwBuild) || 0);
    const curUp = Number(status.uptimeSec || (status.telemetry && status.telemetry.bootUptimeSec) || (status.health && status.health.uptimeSec) || 0);

    if (spec.mode === 'ota_build'){
      const startBld = Number(job.startFwBuild || 0);
      if ((curBuild > 0 && startBld > 0 && curBuild > startBld) ||
          (curBuild > 0 && startBld === 0 && job.stage === 'received')){
        return 'OTA flash verified — ESP32 booted into Build #' + curBuild + (status.fwVersion ? (' (v' + status.fwVersion + ')') : '');
      }
      return null;
    }
    if (spec.mode === 'reboot'){
      if (job.startUptimeSec > 15 && curUp > 0 && curUp < job.startUptimeSec){
        return (act === 'formatFs' ? 'LittleFS formatted & ESP32 rebooted cleanly' : 'ESP32 rebooted & back online') + ' (uptime ' + curUp + 's)';
      }
      return null;
    }
    if (spec.mode === 'fresh_status'){
      if (Number(status.lastSeen || 0) * 1000 >= job.startedAt - 1000){
        return 'Live ESP32 health refreshed';
      }
      return null;
    }
    if (spec.mode === 'state'){
      const stSeenMs = Number(status.lastSeen || 0) * 1000;
      const freshAfterStart = (stSeenMs > 0 && job.startedAt && stSeenMs >= job.startedAt) || job.stage === 'received';
      if (!freshAfterStart) return null;
      if (act === 'setPowerMode' && String(status.powerMode || '').toLowerCase() === String(job.payload.mode || '').toLowerCase()){
        return 'Power mode confirmed active: ' + status.powerMode;
      }
      if (act === 'addWifi' && status.wifi && Array.isArray(status.wifi.networks) &&
          status.wifi.networks.some(n => n && n.ssid === job.payload.ssid)){
        return 'Wi-Fi "' + job.payload.ssid + '" confirmed saved on ESP32';
      }
      if (act === 'removeWifi' && status.wifi && Array.isArray(status.wifi.networks) &&
          !status.wifi.networks.some(n => n && n.ssid === job.payload.ssid)){
        return 'Wi-Fi "' + job.payload.ssid + '" confirmed removed from ESP32';
      }
      if (act === 'setPreferredWifi' && status.wifi && String(status.wifi.preferred || '') === String(job.payload.ssid || '')){
        return job.payload.ssid ? ('Preferred Wi-Fi confirmed: ' + job.payload.ssid) : 'Preferred Wi-Fi cleared';
      }
      if ((act === 'setBatteryTrack' || act === 'setTelemetry') && status.telemetry &&
          Boolean(status.telemetry.battEnabled) === (String(job.payload.enabled) === '1' || job.payload.enabled === true)){
        return 'Battery tracker ' + (status.telemetry.battEnabled ? 'started' : 'paused');
      }
      if (act === 'setWifiTrack' && status.telemetry &&
          Boolean(status.telemetry.wifiEnabled) === (String(job.payload.enabled) === '1' || job.payload.enabled === true)){
        return 'Wi-Fi tracker ' + (status.telemetry.wifiEnabled ? 'started' : 'paused');
      }
      if (act === 'setStartVoltage' && status.telemetry && Number.isFinite(Number(status.telemetry.startVolts)) &&
          Math.abs(Number(status.telemetry.startVolts) - Number(job.payload.startVolts)) < 0.05){
        return 'Start voltage confirmed: ' + Number(status.telemetry.startVolts).toFixed(2) + 'V';
      }
    }
    return null;
  }

  function finalizeActiveCmdJob(finalStage, detailMsg){
    if (cmdPollTimer){ clearInterval(cmdPollTimer); cmdPollTimer = null; }
    if (cmdClockTimer){ clearInterval(cmdClockTimer); cmdClockTimer = null; }
    if (activeCmdJob){
      activeCmdJob.stage = finalStage;
      activeCmdJob.detail = detailMsg || activeCmdJob.detail;
      activeCmdJob.finishedAt = Date.now();
      activeCmdJob.durationMs = activeCmdJob.startedAt ? Math.max(0, activeCmdJob.finishedAt - activeCmdJob.startedAt) : 0;
      if (finalStage === 'completed' && activeCmdJob.payload && activeCmdJob.payload.action && activeCmdJob.durationMs > 0){
        recordProcessTiming(activeCmdJob.payload.action, activeCmdJob.durationMs);
      }
      // Mask any passwords/secrets before storing in offline history
      activeCmdJob.displayPayload = sanitizePayloadForStorage(activeCmdJob.payload);
      if (activeCmdJob.hasSensitive) activeCmdJob.payload = activeCmdJob.displayPayload;
      cmdHistory.unshift(activeCmdJob);
      if (cmdHistory.length > CMD_HISTORY_MAX) cmdHistory.length = CMD_HISTORY_MAX;
      activeCmdJob = null;
    }
    pendingCmdId = '';
    persistCmdQueueAndHistory();
    renderCmdQueueSection();
    if (cmdQueue.some(j => j.stage === 'queued')){
      clearTimeout(cmdNextTimer);
      cmdNextTimer = setTimeout(() => processNextCmdQueue(), 500);
    }
  }

  function setCloudCmdStatus(msg, cls){
    const el = document.getElementById('cloud-cmd-status');
    if (!el) return;
    el.textContent = msg || '';
    el.className = 'cloud-cmd-bar' + (cls ? (' ' + cls) : '');
  }

  function resolveCmdSlotEl(slotKey){
    if (typeof slotKey === 'string' && slotKey){
      const found = document.querySelector('.inline-cmd-slot[data-cmd-slot="' + slotKey + '"]');
      if (found) return found;
    }
    return document.querySelector('.inline-cmd-slot[data-cmd-slot="home-actions"]') || document.getElementById('cmd-stepper-fallback-host');
  }

  function mountStepperIntoSlot(slotKey){
    const box = document.getElementById('cmd-stepper');
    const slot = resolveCmdSlotEl(slotKey);
    if (!box || !slot) return;
    if (box.parentElement !== slot){
      slot.appendChild(box);
    }
    activeCmdSlotKey = slotKey || 'home-actions';
  }

  function dismissCmdStepper(){
    if (cmdAutoHideTimer){ clearTimeout(cmdAutoHideTimer); cmdAutoHideTimer = null; }
    if (!activeCmdJob){
      if (cmdPollTimer){ clearInterval(cmdPollTimer); cmdPollTimer = null; }
      if (cmdClockTimer){ clearInterval(cmdClockTimer); cmdClockTimer = null; }
    }
    const box = document.getElementById('cmd-stepper');
    if (box){
      box.classList.remove('show', 'is-done', 'is-err');
    }
  }

  function updateCmdStepper(stage, detailMsg){
    const box = document.getElementById('cmd-stepper');
    const titleEl = document.getElementById('cmd-stepper-title');
    const timeEl = document.getElementById('cmd-stepper-time');
    const footEl = document.getElementById('cmd-stepper-foot');
    const closeBtn = document.getElementById('cmd-stepper-close');
    if (!box) return;
    if (cmdAutoHideTimer){ clearTimeout(cmdAutoHideTimer); cmdAutoHideTimer = null; }

    box.classList.remove('is-done', 'is-err');
    box.classList.add('show');
    if (titleEl) titleEl.textContent = pendingCmdLabel || 'Applying Change';
    if (timeEl && pendingCmdStartMs){
      timeEl.textContent = ((Date.now() - pendingCmdStartMs) / 1000).toFixed(1) + 's';
    }
    if (footEl) footEl.textContent = detailMsg || '';
    if (closeBtn) closeBtn.style.display = (stage === 'error' || stage === 'send_error') ? 'inline-flex' : 'none';

    const s = [
      document.getElementById('cstep-1'),
      document.getElementById('cstep-2'),
      document.getElementById('cstep-3'),
      document.getElementById('cstep-4')
    ];
    const setSt = (el, cls, icon) => {
      if (!el) return;
      el.className = 'cmd-step' + (cls ? (' ' + cls) : '');
      const dot = el.querySelector('.cmd-step-dot');
      if (dot) dot.textContent = icon;
    };

    if (stage !== 'hold_offline') hideOfflineHoldPrompt();
    if (stage === 'hold_offline'){
      setSt(s[0], '', '1'); setSt(s[1], '', '2'); setSt(s[2], '', '3'); setSt(s[3], '', '4');
      if (timeEl) timeEl.textContent = 'HOLD';
      if (closeBtn) closeBtn.style.display = 'inline-flex';
    } else if (stage === 'sending'){
      setSt(s[0], 'active', '1'); setSt(s[1], '', '2'); setSt(s[2], '', '3'); setSt(s[3], '', '4');
    } else if (stage === 'sent'){
      setSt(s[0], 'done', '✓'); setSt(s[1], 'active', '2'); setSt(s[2], '', '3'); setSt(s[3], '', '4');
    } else if (stage === 'received'){
      setSt(s[0], 'done', '✓'); setSt(s[1], 'done', '✓'); setSt(s[2], 'active', '3'); setSt(s[3], '', '4');
    } else if (stage === 'completed'){
      setSt(s[0], 'done', '✓'); setSt(s[1], 'done', '✓'); setSt(s[2], 'done', '✓'); setSt(s[3], 'done', '✓');
      box.classList.add('is-done');
      if (cmdClockTimer){ clearInterval(cmdClockTimer); cmdClockTimer = null; }
      if (closeBtn) closeBtn.style.display = 'inline-flex';
      cmdAutoHideTimer = setTimeout(() => {
        dismissCmdStepper();
      }, 4500);
    } else if (stage === 'error'){
      setSt(s[0], 'done', '✓'); setSt(s[1], 'done', '✓'); setSt(s[2], 'err', '!'); setSt(s[3], 'err', '✕');
      box.classList.add('is-err');
      if (cmdClockTimer){ clearInterval(cmdClockTimer); cmdClockTimer = null; }
    } else if (stage === 'send_error'){
      setSt(s[0], 'err', '!'); setSt(s[1], '', '2'); setSt(s[2], '', '3'); setSt(s[3], '', '4');
      box.classList.add('is-err');
      if (cmdClockTimer){ clearInterval(cmdClockTimer); cmdClockTimer = null; }
    }
  }

  function fmtBytes(b){
    b = Number(b || 0);
    if (b < 1024) return b + ' B';
    if (b < 1024 * 1024) return (b / 1024).toFixed(1) + ' KB';
    return (b / (1024 * 1024)).toFixed(2) + ' MB';
  }

  // ---------- Battery Run & Telemetry UI (v3.9.2 — Separate Battery/WiFi + Start Voltage SOC) ----------
  const PACK_MAH_LS = 'rl_pack_mah';
  let lastBattTrackOn = false;
  let lastWifiTrackOn = false;

  function liionVoltageToPct(v){
    v = Number(v);
    if (!Number.isFinite(v) || v <= 0) return 100;
    const pts = [
      [3.00, 0], [3.30, 3], [3.50, 10], [3.65, 22], [3.75, 40],
      [3.85, 58], [3.95, 72], [4.05, 85], [4.15, 95], [4.20, 100]
    ];
    if (v <= pts[0][0]) return 0;
    if (v >= pts[pts.length - 1][0]) return 100;
    for (let i = 1; i < pts.length; i++){
      if (v <= pts[i][0]){
        const [v0, p0] = pts[i - 1], [v1, p1] = pts[i];
        return Math.round(p0 + ((v - v0) / (v1 - v0)) * (p1 - p0));
      }
    }
    return 100;
  }

  function getPackMah(){
    try {
      const v = Number(localStorage.getItem(PACK_MAH_LS));
      if (v >= 300 && v <= 20000) return v;
    } catch(e) {}
    return 2400;
  }

  function savePackMah(){
    const el = document.getElementById('pack-mah-input');
    if (!el) return;
    const v = Math.max(300, Math.min(20000, Number(el.value) || 2400));
    el.value = v;
    try { localStorage.setItem(PACK_MAH_LS, String(v)); } catch(e) {}
    if (lastFetchedStatus) renderTelemetryCard(lastFetchedStatus.telemetry, lastFetchedStatus.powerMode);
  }

  function fmtDurShort(sec){
    sec = Math.max(0, Math.floor(Number(sec || 0)));
    const d = Math.floor(sec / 86400);
    const h = Math.floor((sec % 86400) / 3600);
    const m = Math.floor((sec % 3600) / 60);
    const s = sec % 60;
    if (d > 0) return d + 'd ' + h + 'h ' + m + 'm';
    if (h > 0) return h + 'h ' + m + 'm';
    if (m > 0) return m + 'm ' + s + 's';
    return s + 's';
  }

  function renderTelemetryCard(t, activePowerMode){
    const body = document.getElementById('cloud-telemetry-body');
    const bPill = document.getElementById('telem-batt-pill');
    const wPill = document.getElementById('telem-wifi-pill');
    const bBtn  = document.getElementById('btn-batt-toggle');
    const wBtn  = document.getElementById('btn-wifi-toggle');
    const vInp  = document.getElementById('start-volt-input');
    const vSoc  = document.getElementById('start-volt-soc');
    const hint  = document.getElementById('pack-usable-hint');
    const inp   = document.getElementById('pack-mah-input');

    const packMah = getPackMah();
    if (inp && document.activeElement !== inp) inp.value = packMah;
    const fullUsable5vMah = Math.round(packMah * (3.7 / 5.12) * 0.83);
    if (hint) hint.textContent = '~' + fullUsable5vMah + ' mAh usable @ 5.12V';
    if (!body) return;

    if (!t){
      if (bPill){ bPill.textContent = 'Update FW'; bPill.className = 'status-pill warn'; }
      if (wPill){ wPill.textContent = 'Update FW'; wPill.className = 'status-pill warn'; }
      body.innerHTML = '<div class="ota-meta">Flash v3.9.2 firmware to enable separate Battery/WiFi tracking &amp; manual start voltage.</div>';
      return;
    }

    lastBattTrackOn = (t.battEnabled !== undefined) ? !!t.battEnabled : !!t.enabled;
    lastWifiTrackOn = (t.wifiEnabled !== undefined) ? !!t.wifiEnabled : !!t.enabled;

    if (bPill){
      bPill.textContent = lastBattTrackOn ? 'Batt ON' : 'Batt Off';
      bPill.className = 'status-pill ' + (lastBattTrackOn ? 'ok' : 'warn');
    }
    if (wPill){
      wPill.textContent = lastWifiTrackOn ? 'WiFi ON' : 'WiFi Off';
      wPill.className = 'status-pill ' + (lastWifiTrackOn ? 'ok' : 'warn');
    }
    if (bBtn) bBtn.textContent = lastBattTrackOn ? 'Pause Battery' : 'Start Battery';
    if (wBtn) wBtn.textContent = lastWifiTrackOn ? 'Pause WiFi' : 'Start WiFi';

    const startV = Number(t.startVolts || 0);
    if (vInp && document.activeElement !== vInp && startV > 0){
      vInp.value = startV.toFixed(2);
    }
    const startPct = startV > 0 ? liionVoltageToPct(startV) : 100;
    if (vSoc){
      vSoc.textContent = startV > 0 ? ('Start: ' + startV.toFixed(2) + 'V (~' + startPct + '%)') : 'Not set (assumes 4.20V / 100%)';
    }

    const startUsableMah = fullUsable5vMah * (startPct / 100);
    const MA = { normal: 130, low: 72, medium: 57, high: 38 };
    const modeTotalSec = (t.normalSec || 0) + (t.lowSec || 0) + (t.mediumSec || 0) + (t.highSec || 0);
    const usedMah =
      ((t.normalSec || 0) / 3600) * MA.normal +
      ((t.lowSec    || 0) / 3600) * MA.low +
      ((t.mediumSec || 0) / 3600) * MA.medium +
      ((t.highSec   || 0) / 3600) * MA.high;
    const remMah = Math.max(0, startUsableMah - usedMah);
    const pctLeft = Math.max(0, Math.min(100, Math.round((remMah / Math.max(1, fullUsable5vMah)) * 100)));
    const avgMa = (modeTotalSec > 0) ? (usedMah / (modeTotalSec / 3600)) : 0;
    const curMode = String(activePowerMode || 'normal').toLowerCase();
    const curDraw = MA[curMode] || MA.normal;
    const remHours = remMah / curDraw;

    const wifiTotal = (t.wifiConnSec || 0) + (t.wifiDiscSec || 0);
    const wifiPct = wifiTotal > 0 ? Math.max(0, Math.min(100, Math.round(((t.wifiConnSec || 0) / wifiTotal) * 100))) : null;
    const wifiBarScale = wifiPct !== null ? (wifiPct / 100) : 0;
    const avgConnStr = t.avgWifiConnMs ? ((t.avgWifiConnMs / 1000).toFixed(1) + 's') : '—';

    let resetRowsHtml = '';
    if (t.resetLog){
      const items = String(t.resetLog).split('|').filter(Boolean);
      resetRowsHtml = '<div class="telem-reset-list">' + items.map(entry => {
        const parts = entry.split('@');
        const reason = parts[0] || 'Unknown';
        const ep = Number(parts[1] || 0);
        const when = ep > 1600000000 ? formatFull(ep * 1000, true) : 'pre-NTP';
        return '<div class="telem-reset-item"><span>' + escapeHtml(reason) + '</span><span>' + escapeHtml(when) + '</span></div>';
      }).join('') + '</div>';
    }

    // Preserve user-expanded state & reset log <details> open state across live updates
    const prevBattOpen = !!body.querySelector('[data-telem-block="batt"].is-expanded');
    const prevWifiOpen = !!body.querySelector('[data-telem-block="wifi"].is-expanded');
    const prevResetOpen = !!body.querySelector('details[data-telem-reset][open]');

    body.innerHTML =
      '<div class="storage-block expandable-inner' + (prevBattOpen ? ' is-expanded' : '') + '" data-telem-block="batt" onclick="event.stopPropagation(); toggleInnerDetail(event, this)">' +
        '<div class="storage-row-head"><span>Estimated Battery Remaining</span>' +
        '<span class="storage-row-val">' + pctLeft + '% · ~' + remHours.toFixed(1) + 'h left (' + escapeHtml(curMode) + ')</span></div>' +
        '<div class="storage-track"><div class="storage-fill ram" style="transform:scaleX(' + (pctLeft / 100).toFixed(3) + ')"></div></div>' +
        '<div class="inner-detail-drawer"><div class="inner-detail-content">' +
          '<div class="storage-sub-grid">' +
            '<div class="storage-mini"><div class="storage-mini-label">Start → Est. Now</div><div class="storage-mini-val">' + (startV > 0 ? (startV.toFixed(2) + 'V (' + startPct + '%)') : '100%') + ' → ' + pctLeft + '%</div></div>' +
            '<div class="storage-mini"><div class="storage-mini-label">Tracked Run Uptime</div><div class="storage-mini-val">' + fmtDurShort(t.sessionUptimeSec) + '</div></div>' +
            '<div class="storage-mini"><div class="storage-mini-label">Current Boot Uptime</div><div class="storage-mini-val">' + fmtDurShort(t.bootUptimeSec) + '</div></div>' +
            '<div class="storage-mini"><div class="storage-mini-label">Est. Used / Avg Draw</div><div class="storage-mini-val">' + Math.round(usedMah) + ' mAh · ' + (avgMa ? Math.round(avgMa) + ' mA' : '—') + '</div></div>' +
            '<div class="storage-mini"><div class="storage-mini-label">Normal / Low</div><div class="storage-mini-val">' + fmtDurShort(t.normalSec) + ' / ' + fmtDurShort(t.lowSec) + '</div></div>' +
            '<div class="storage-mini"><div class="storage-mini-label">Medium / High</div><div class="storage-mini-val">' + fmtDurShort(t.mediumSec) + ' / ' + fmtDurShort(t.highSec) + '</div></div>' +
            '<div class="storage-mini span-full"><div class="storage-mini-label">Boots / Crashes</div><div class="storage-mini-val">' + (Number(t.bootCount) || 0) + ' / ' + (Number(t.crashCount) || 0) + ' (' + escapeHtml(t.lastReset || '—') + ')</div></div>' +
          '</div>' +
          (resetRowsHtml ? ('<details class="ota-details" data-telem-reset' + (prevResetOpen ? ' open' : '') + ' style="margin-top:10px;padding-top:8px;" onclick="event.stopPropagation()"><summary>Recent Reset &amp; Crash Log</summary>' + resetRowsHtml + '</details>') : '') +
        '</div></div>' +
      '</div>' +
      '<div class="storage-block expandable-inner' + (prevWifiOpen ? ' is-expanded' : '') + '" data-telem-block="wifi" onclick="event.stopPropagation(); toggleInnerDetail(event, this)">' +
        '<div class="storage-row-head"><span>WiFi Connection Telemetry</span>' +
        '<span class="storage-row-val">' + (wifiPct !== null ? ('Up ' + wifiPct + '%') : 'No data') + ' · avg join ' + avgConnStr + '</span></div>' +
        '<div class="storage-track"><div class="storage-fill fs" style="transform:scaleX(' + wifiBarScale.toFixed(3) + ')"></div></div>' +
        '<div class="inner-detail-drawer"><div class="inner-detail-content">' +
          '<div class="storage-sub-grid">' +
            '<div class="storage-mini"><div class="storage-mini-label">WiFi Connected</div><div class="storage-mini-val">' + fmtDurShort(t.wifiConnSec) + '</div></div>' +
            '<div class="storage-mini"><div class="storage-mini-label">WiFi Disconnected</div><div class="storage-mini-val">' + fmtDurShort(t.wifiDiscSec) + '</div></div>' +
            '<div class="storage-mini"><div class="storage-mini-label">Total Joins</div><div class="storage-mini-val">' + (Number(t.wifiReconnects) || 0) + '</div></div>' +
            '<div class="storage-mini"><div class="storage-mini-label">Avg Join Speed</div><div class="storage-mini-val">' + avgConnStr + '</div></div>' +
          '</div>' +
        '</div></div>' +
      '</div>';
  }

  function parseValidatedStartVoltage(required){
    const vStr = (document.getElementById('start-volt-input')?.value || '').trim();
    if (!vStr) return required ? null : '';
    const v = Number(vStr);
    if (!Number.isFinite(v) || v < 2.5 || v > 4.5){
      showToast('Voltage must be between 2.50 and 4.50 V');
      return null;
    }
    return v.toFixed(2);
  }

  function cloudToggleBatteryTrack(){
    const nextEn = !lastBattTrackOn;
    const payload = { action: 'setBatteryTrack', enabled: nextEn ? '1' : '0' };
    if (nextEn){
      const v = parseValidatedStartVoltage(false);
      if (v === null) return;
      if (v) payload.startVolts = v;
    }
    sendCloudCommand(payload, nextEn ? 'Starting battery run tracking…' : 'Pausing battery run tracking…', 'telemetry-control');
  }

  function cloudSaveStartVoltage(){
    const v = parseValidatedStartVoltage(true);
    if (!v) return;
    sendCloudCommand({ action: 'setStartVoltage', startVolts: v }, 'Saving start voltage (' + v + 'V)…', 'telemetry-control');
  }

  function cloudResetBatteryTrack(){
    if (!confirm('Reset battery uptime, power-mode time, and boot/crash counters to 0?')) return;
    const v = parseValidatedStartVoltage(false);
    if (v === null) return;
    const payload = { action: 'resetBatteryTrack' };
    if (v) payload.startVolts = v;
    sendCloudCommand(payload, 'Resetting battery run counters…', 'telemetry-control');
  }

  function cloudToggleWifiTrack(){
    const nextEn = !lastWifiTrackOn;
    sendCloudCommand({ action: 'setWifiTrack', enabled: nextEn ? '1' : '0' }, nextEn ? 'Starting WiFi duration tracking…' : 'Pausing WiFi duration tracking…', 'telemetry-control');
  }

  function cloudResetWifiTrack(){
    if (!confirm('Reset WiFi connected/disconnected durations and join stats to 0?')) return;
    sendCloudCommand({ action: 'resetWifiTrack' }, 'Resetting WiFi tracking counters…', 'telemetry-control');
  }

  function renderStorageCard(st){
    const body = document.getElementById('cloud-storage-body');
    const sumEl = document.getElementById('system-minimal-summary');
    if (!body) return;
    if (!st){
      body.innerHTML = '<div class="ota-meta">Flash v3.6.0+ firmware to see live Flash, LittleFS, Queue, and RAM usage.</div>';
      if (sumEl) sumEl.textContent = 'Waiting for telemetry…';
      return;
    }
    const appPct = st.otaSlotKb ? Math.min(100, Math.round((st.sketchKb / st.otaSlotKb) * 100)) : 0;
    const appFree = Math.max(0, (st.otaSlotKb || 0) - (st.sketchKb || 0));
    const fsTotal = st.fsTotalBytes || 0;
    const prevPend = Number(window._espPendingQueueCount || 0);
    window._espPendingQueueCount = Number(st.pendingCount || 0);
    if (prevPend > 0 && window._espPendingQueueCount === 0 && typeof renderUnindexedRecoveryCard === 'function'){
      setTimeout(() => { try { renderUnindexedRecoveryCard(); } catch(_){} }, 400);
    }
    const fsUsed  = st.fsUsedBytes || 0;
    const fsPct   = fsTotal ? Math.min(100, Math.round((fsUsed / fsTotal) * 100)) : 0;
    const otherFs = Math.max(0, fsUsed - (st.pendingBytes || 0) - (st.wifiBytes || 0));
    const ramTotal = st.heapTotalKb || 0;
    const ramUsed  = Math.max(0, ramTotal - (st.heapFreeKb || 0));
    const ramPct   = ramTotal ? Math.min(100, Math.round((ramUsed / ramTotal) * 100)) : 0;

    if (sumEl){
      sumEl.textContent = 'Flash ' + appPct + '% · FS ' + fsPct + '% · RAM ' + ramPct + '%';
    }

    const expFlash = !!body.querySelector('[data-st-block="flash"].is-expanded');
    const expFs    = !!body.querySelector('[data-st-block="fs"].is-expanded');
    const expRam   = !!body.querySelector('[data-st-block="ram"].is-expanded');
    const maxAllocTile = st.heapMaxAllocKb !== undefined
      ? '<div class="storage-mini"><div class="storage-mini-label">Max Contiguous Block</div><div class="storage-mini-val">' + Number(st.heapMaxAllocKb) + ' KB</div></div>'
      : '';

    body.innerHTML =
      '<div class="storage-block expandable-inner' + (expFlash ? ' is-expanded' : '') + '" data-st-block="flash" onclick="toggleInnerDetail(event, this)">' +
        '<div class="storage-row-head"><span>Firmware Flash</span>' +
        '<span class="storage-row-val">' + appPct + '% · ' + Number(st.sketchKb || 0) + '/' + Number(st.otaSlotKb || 0) + ' KB</span></div>' +
        '<div class="storage-track"><div class="storage-fill" style="transform:scaleX(' + (appPct / 100).toFixed(3) + ')"></div></div>' +
        '<div class="inner-detail-drawer"><div class="inner-detail-content">' +
          '<div class="storage-sub-grid">' +
            '<div class="storage-mini"><div class="storage-mini-label">Active Firmware</div><div class="storage-mini-val">' + Number(st.sketchKb || 0) + ' KB</div></div>' +
            '<div class="storage-mini"><div class="storage-mini-label">OTA Headroom</div><div class="storage-mini-val">' + appFree + ' KB free</div></div>' +
            '<div class="storage-mini"><div class="storage-mini-label">Total Flash</div><div class="storage-mini-val">' + (Number(st.flashKb) || 4096) + ' KB (A/B)</div></div>' +
          '</div>' +
        '</div></div>' +
      '</div>' +
      '<div class="storage-block expandable-inner' + (expFs ? ' is-expanded' : '') + '" data-st-block="fs" onclick="toggleInnerDetail(event, this)">' +
        '<div class="storage-row-head"><span>LittleFS Storage</span>' +
        '<span class="storage-row-val">' + fsPct + '% · ' + fmtBytes(fsUsed) + '/' + fmtBytes(fsTotal) + '</span></div>' +
        '<div class="storage-track"><div class="storage-fill fs" style="transform:scaleX(' + (fsPct / 100).toFixed(3) + ')"></div></div>' +
        '<div class="inner-detail-drawer"><div class="inner-detail-content">' +
          '<div class="storage-sub-grid">' +
            '<div class="storage-mini"><div class="storage-mini-label">Offline Queue (/pending.txt)</div><div class="storage-mini-val">' + fmtBytes(st.pendingBytes) + ' (' + (Number(st.pendingCount) || 0) + ' rows)</div></div>' +
            '<div class="storage-mini"><div class="storage-mini-label">Saved WiFi (/wifi_networks.txt)</div><div class="storage-mini-val">' + fmtBytes(st.wifiBytes) + '</div></div>' +
            '<div class="storage-mini"><div class="storage-mini-label">FS Overhead / Other</div><div class="storage-mini-val">' + fmtBytes(otherFs) + '</div></div>' +
            '<div class="storage-mini"><div class="storage-mini-label">Queue Safety Cap</div><div class="storage-mini-val">' + fmtBytes(st.queueCapBytes) + '</div></div>' +
          '</div>' +
        '</div></div>' +
      '</div>' +
      '<div class="storage-block expandable-inner' + (expRam ? ' is-expanded' : '') + '" data-st-block="ram" onclick="toggleInnerDetail(event, this)">' +
        '<div class="storage-row-head"><span>Live RAM (Heap)</span>' +
        '<span class="storage-row-val">' + ramPct + '% · ' + ramUsed + '/' + ramTotal + ' KB</span></div>' +
        '<div class="storage-track"><div class="storage-fill ram" style="transform:scaleX(' + (ramPct / 100).toFixed(3) + ')"></div></div>' +
        '<div class="inner-detail-drawer"><div class="inner-detail-content">' +
          '<div class="storage-sub-grid">' +
            '<div class="storage-mini"><div class="storage-mini-label">Free RAM Now</div><div class="storage-mini-val">' + (Number(st.heapFreeKb) || 0) + ' KB</div></div>' +
            '<div class="storage-mini"><div class="storage-mini-label">Lowest Free (Boot Min)</div><div class="storage-mini-val">' + (Number(st.heapMinFreeKb) || 0) + ' KB</div></div>' +
            maxAllocTile +
          '</div>' +
        '</div></div>' +
      '</div>';
  }

  let lastCloudPanelSig = '';
  function renderCloudPanelsIfChanged(status){
    const tClean = (status && status.telemetry) ? Object.assign({}, status.telemetry, { bootUptimeSec: undefined, secondsAgo: undefined }) : null;
    const hClean = (status && status.health) ? Object.assign({}, status.health, { uptimeSec: undefined }) : null;
    const sig = JSON.stringify({
      health: hClean,
      wifi: status && status.wifi,
      ota: status && status.ota,
      telemetry: tClean,
      storage: status && status.storage,
      powerMode: status && status.powerMode,
      ssid: status && status.ssid,
      lastCmdId: status && status.lastCmdId,
      lastCmdStage: status && status.lastCmdStage,
      lastCmdResult: status && status.lastCmdResult,
      packMah: getPackMah()
    });
    if (sig === lastCloudPanelSig) return;
    lastCloudPanelSig = sig;
    renderCloudPanels(status);
  }

  function renderCloudPanels(status){
    const healthEl = document.getElementById('cloud-health-list');
    if (healthEl){
      const h = status && status.health;
      if (!h){
        healthEl.innerHTML = '<div class="health-row"><div><div class="health-name">Cloud Health</div><div class="health-detail">Flash the latest room_logger.ino once to stream live health &amp; cloud commands here.</div></div><span class="status-pill warn">Update FW</span></div>';
      } else {
        const rows = [];
        if (h.firebase){
          const fbCls = !h.firebase.attempted ? 'warn' : (h.firebase.ok ? 'ok' : 'err');
          const fbBadge = !h.firebase.attempted ? 'No data' : (h.firebase.ok ? 'OK' : 'Failing');
          const fbDet = !h.firebase.attempted ? 'No upload attempted yet this boot.'
            : ((h.firebase.ok ? 'Last upload succeeded ' : 'Last attempt failed ') + h.firebase.secondsAgo + 's ago.');
          rows.push(['Cloud — Firebase', fbDet, fbBadge, fbCls]);
        }
        if (h.rtc){
          const diag = h.rtc.diag ? (' (' + h.rtc.diag + ')') : '';
          const rCls = !h.rtc.present ? 'err' : (!h.rtc.timeValid ? 'warn' : 'ok');
          const rBadge = !h.rtc.present ? 'Not found' : (!h.rtc.timeValid ? 'Unset' : 'OK');
          const rDet = !h.rtc.present ? ('No RTC detected on I2C' + diag)
            : (!h.rtc.timeValid ? ('Present, clock unset' + diag) : ('Present & keeping time' + diag));
          rows.push(['RTC (clock)', rDet, rBadge, rCls]);
        }
        if (h.dht){
          const dCls = (!h.dht.everRead || h.dht.stale) ? 'err' : 'ok';
          const dBadge = !h.dht.everRead ? 'No data' : (h.dht.stale ? 'Stale' : 'OK');
          const dDet = !h.dht.everRead ? 'No successful reading yet this boot.'
            : (h.dht.temp + '°C / ' + h.dht.hum + '% (' + h.dht.secondsAgo + 's ago)');
          rows.push(['DHT22 (sensor)', dDet, dBadge, dCls]);
        }
        if (h.power){
          const pm = h.power.mode || 'normal';
          const pDet = h.power.cpuMhz + ' MHz · read every ' + Math.round((h.power.readIntervalMs || 60000) / 1000) + 's';
          rows.push(['Power mode', pDet, pm.charAt(0).toUpperCase() + pm.slice(1), pm === 'normal' ? 'ok' : 'warn']);
        }
        if (h.ota){
          const okSlot = (h.ota.slotKb || 0) >= 1500;
          rows.push(['OTA partition slot', 'App ' + h.ota.sketchKb + ' KB / ' + h.ota.slotKb + ' KB slot', h.ota.slotKb + ' KB', okSlot ? 'ok' : 'warn']);
        }
        healthEl.innerHTML = rows.map(r =>
          '<div class="health-row"><div><div class="health-name">' + escapeHtml(r[0]) +
          '</div><div class="health-detail">' + escapeHtml(r[1]) +
          '</div></div><span class="status-pill ' + r[3] + '">' + escapeHtml(r[2]) + '</span></div>'
        ).join('');
      }
    }

    const activeMode = (status && status.powerMode ? String(status.powerMode).toLowerCase() : 'normal');
    document.querySelectorAll('#cloud-power-grid .power-opt').forEach(btn => {
      btn.classList.toggle('active', btn.dataset.pm === activeMode);
    });

    const wifiEl = document.getElementById('cloud-wifi-list');
    if (wifiEl){
      const w = status && status.wifi;
      if (!w || !Array.isArray(w.networks)){
        wifiEl.innerHTML = '<div class="ota-meta">Waiting for firmware v3.5+ status sync…</div>';
      } else if (!w.networks.length){
        wifiEl.innerHTML = '<div class="ota-meta">No saved networks reported.</div>';
      } else {
        const pref = w.preferred || '';
        const curSsid = status.ssid || '';
        wifiEl.innerHTML = w.networks.map(net => {
          const isCur = net.ssid === curSsid;
          const isPref = net.ssid === pref;
          const pills = (isCur ? '<span class="status-pill ok">Connected</span>' : '') +
                        (isPref ? '<span class="status-pill warn">Preferred</span>' : '');
          const sub = net.ip ? ('Static IP: ' + net.ip) : 'DHCP';
          const safeSsid = escapeHtml(net.ssid);
          const prefBtn = isPref
            ? '<button type="button" class="btn-ghost" data-wifi-act="pref" data-ssid="">Clear Pref</button>'
            : '<button type="button" class="btn-ghost" data-wifi-act="pref" data-ssid="' + safeSsid + '">Set Preferred</button>';
          const remBtn = w.networks.length > 1
            ? '<button type="button" class="btn-ghost" data-wifi-act="remove" data-ssid="' + safeSsid + '">Remove</button>' : '';
          return '<div class="wifi-item"><div><div class="wifi-ssid">' + escapeHtml(net.ssid) + pills +
                 '</div><div class="wifi-sub">' + escapeHtml(sub) + '</div></div>' +
                 '<div class="wifi-actions">' + prefBtn + remBtn + '</div></div>';
        }).join('');
      }
    }

    const openFbBtn = document.getElementById('btn-open-fallback');
    if (openFbBtn && status && status.wifi && status.wifi.openFallback !== undefined){
      window._lastOpenFallbackOn = !!status.wifi.openFallback;
      openFbBtn.textContent = 'Open Fallback: ' + (window._lastOpenFallbackOn ? 'ON' : 'OFF');
    }

    const otaStEl = document.getElementById('cloud-ota-status');
    if (otaStEl && status && status.ota && status.ota.msg){
      otaStEl.innerHTML = 'ESP32 OTA status: <b>' + escapeHtml(status.ota.state || 'idle') + '</b> — ' + escapeHtml(status.ota.msg);
    }

    renderTelemetryCard(status && status.telemetry, status && status.powerMode);
    renderStorageCard(status && status.storage);
    if (typeof syncCloudQueueStatus === 'function') syncCloudQueueStatus(status);
    if (typeof renderFirmwareSyncState === 'function') renderFirmwareSyncState();
    if (typeof renderAirIntelCard === 'function') renderAirIntelCard();
    renderMinimalSummaries(status);

  }

  function checkPendingCmdAck(status){
    if (!pendingCmdId || !status) return;
    const act = activeCmdJob && activeCmdJob.payload ? activeCmdJob.payload.action : '';
    const spec = getProcessSpec(act);
    const isOta = act === 'otaUrl';

    // 1. Direct ESP32 ACK matching this exact command ID
    if (String(status.lastCmdId || '') === pendingCmdId){
      const stg = String(status.lastCmdStage || 'completed');
      if (stg === 'received'){
        const detail = (isOta && status.ota && status.ota.msg)
          ? ('ESP32: ' + status.ota.msg)
          : ('Order received — ESP32 is ' + (spec.steps[2] || 'working on it').toLowerCase() + '…');
        if (activeCmdJob){
          activeCmdJob.stage = 'received';
          activeCmdJob.orderReceivedAt = activeCmdJob.orderReceivedAt || Date.now();
          activeCmdJob.detail = detail;
          renderCmdQueueSection();
        }
        updateCmdStepper('received', detail);
        setCloudCmdStatus(detail, 'warn');
        if (spec.mode === 'accept_received'){
          const okMsg = 'Order received — ESP32 applying new Firebase config & reconnecting';
          updateCmdStepper('completed', okMsg);
          setCloudCmdStatus('✓ ' + okMsg, '');
          finalizeActiveCmdJob('completed', okMsg);
        }
        return;
      } else if (stg === 'error'){
        const msg = 'ESP32 reported error: ' + (status.lastCmdResult || 'Failed');
        updateCmdStepper('error', msg);
        setCloudCmdStatus('✕ ESP32: ' + (status.lastCmdResult || 'Failed'), 'err');
        finalizeActiveCmdJob('error', msg);
        return;
      } else {
        const msg = 'Confirmed by ESP32: ' + (status.lastCmdResult || spec.steps[3] || 'Done');
        updateCmdStepper('completed', msg);
        setCloudCmdStatus('✓ ' + (status.lastCmdResult || 'Done'), '');
        stagedPowerMode = null;
        document.querySelectorAll('#cloud-power-grid .power-opt.staged').forEach(b => b.classList.remove('staged'));
        finalizeActiveCmdJob('completed', msg);
        return;
      }
    }

    // 2. Tailored per-process state verification (catches reboots, OTA builds, power/wifi/tracker changes directly)
    const stateVerifiedMsg = verifyProcessByState(activeCmdJob, status);
    if (stateVerifiedMsg){
      updateCmdStepper('completed', stateVerifiedMsg);
      setCloudCmdStatus('✓ ' + stateVerifiedMsg, '');
      stagedPowerMode = null;
      document.querySelectorAll('#cloud-power-grid .power-opt.staged').forEach(b => b.classList.remove('staged'));
      finalizeActiveCmdJob('completed', stateVerifiedMsg);
    }
  }

  function isApkBridge(){
    return !!(window.AndroidBridge && typeof window.AndroidBridge.lanRequest === 'function');
  }

  function apkGetPrefsSafe(){
    if (!isApkBridge()) return null;
    try { return JSON.parse(window.AndroidBridge.getEspPrefs() || '{}'); }
    catch(_){ return null; }
  }

  function initApkLanUi(){
    const card = document.getElementById('card-apk-lan');
    if (!card) return;
    if (!isApkBridge()){ card.style.display = 'none'; return; }
    card.style.display = '';
    const p = apkGetPrefsSafe() || {};
    const uEl = document.getElementById('apk-esp-user');
    const pEl = document.getElementById('apk-esp-pass');
    const dEl = document.getElementById('apk-lan-direct');
    const pill = document.getElementById('apk-lan-pill');
    if (uEl && p.user) uEl.value = p.user;
    if (pEl && p.hasPass) pEl.placeholder = 'Saved on device (enter to change)';
    if (dEl) dEl.checked = p.lanDirect !== false;
    if (pill) pill.textContent = (p.lanDirect !== false) ? 'Direct LAN On' : 'Firebase Mode';
    try {
      const theme = (typeof getActiveTheme === 'function') ? getActiveTheme() : (document.documentElement.getAttribute('data-theme') || 'atelier');
      if (window.AndroidBridge.setTheme) window.AndroidBridge.setTheme(theme);
    } catch(_){}
  }

  function apkSaveLanPrefs(){
    if (!isApkBridge()) return;
    const u = (document.getElementById('apk-esp-user')?.value || '').trim();
    const p = document.getElementById('apk-esp-pass')?.value || '';
    const d = !!document.getElementById('apk-lan-direct')?.checked;
    window.AndroidBridge.saveEspPrefs(u, p, d);
    const pEl = document.getElementById('apk-esp-pass');
    if (pEl){ pEl.value = ''; if (p) pEl.placeholder = 'Saved on device (enter to change)'; }
    const pill = document.getElementById('apk-lan-pill');
    if (pill) pill.textContent = d ? 'Direct LAN On' : 'Firebase Mode';
    showToast('APK auto-login & LAN settings saved');
  }

  function apkOpenEsp(path){
    const ip = (typeof lastKnownDeviceIp === 'string' && lastKnownDeviceIp) ? lastKnownDeviceIp : '';
    if (!ip){ showToast('ESP32 IP not known yet — tap Refresh first'); return; }
    const url = 'http://' + ip + (path || '/');
    if (isApkBridge() && window.AndroidBridge.openEspPage){
      window.AndroidBridge.openEspPage(url);
    } else {
      window.open(url, '_blank');
    }
  }

  function apkOpenC3(){
    const ip = lastKnownC3Ip || '';
    if (!ip){ showToast('ESP32-C3 Mini IP not known yet — tap Refresh first'); return; }
    const url = 'http://' + ip + '/';
    if (isApkBridge() && window.AndroidBridge.openEspPage){
      window.AndroidBridge.openEspPage(url);
    } else {
      window.open(url, '_blank');
    }
  }

  function buildDirectLanCall(payloadObj, ip){
    if (!payloadObj || !ip) return null;
    const enc = (k, v) => encodeURIComponent(k) + '=' + encodeURIComponent(v == null ? '' : String(v));
    switch (payloadObj.action){
      case 'setPowerMode':
        return { url: 'http://' + ip + '/power-saving', method: 'POST', body: enc('mode', payloadObj.mode) };
      case 'addWifi': {
        const parts = [enc('ssid', payloadObj.ssid), enc('password', payloadObj.password || '')];
        if (payloadObj.ip) parts.push(enc('ip', payloadObj.ip));
        if (payloadObj.gateway) parts.push(enc('gateway', payloadObj.gateway));
        if (payloadObj.subnet) parts.push(enc('subnet', payloadObj.subnet));
        if (payloadObj.dns) parts.push(enc('dns', payloadObj.dns));
        return { url: 'http://' + ip + '/wifi', method: 'POST', body: parts.join('&') };
      }
      case 'setPreferredWifi':
        return { url: 'http://' + ip + '/wifi/preferred', method: 'POST', body: enc('ssid', payloadObj.ssid || '') };
      case 'setOpenFallback':
        return { url: 'http://' + ip + '/wifi/open-fallback', method: 'POST', body: enc('enabled', payloadObj.enabled ? '1' : '0') };
      case 'otaUrl':
        return { url: 'http://' + ip + '/update-url', method: 'POST', body: enc('url', payloadObj.url || '') };
      default:
        return null;
    }
  }

  function tryDirectLanCommand(payloadObj){
    if (!isApkBridge()) return null;
    const p = apkGetPrefsSafe();
    if (!p || p.lanDirect === false) return null;
    const ip = (typeof lastKnownDeviceIp === 'string' && lastKnownDeviceIp) ? lastKnownDeviceIp : '';
    const call = buildDirectLanCall(payloadObj, ip);
    if (!call) return null;
    try {
      const raw = window.AndroidBridge.lanRequest(call.url, call.method, call.body);
      const res = JSON.parse(raw || '{}');
      return res;
    } catch(_){
      return null;
    }
  }

  document.addEventListener('DOMContentLoaded', initApkLanUi);

  function sendCloudCommand(payloadObj, waitingMsg, slotKey, forceNow){
    // v3.37.0 APK Direct LAN fast-path: skip Firebase round-trip when on home Wi-Fi
    if (!payloadObj || !payloadObj._skipLan){
      const lanRes = tryDirectLanCommand(payloadObj);
      if (lanRes && lanRes.ok){
        const ms = lanRes.ms || 0;
        const msg = 'Direct LAN applied (' + ms + ' ms)' + (lanRes.body ? (': ' + lanRes.body.slice(0, 80)) : '');
        setCloudCmdStatus(msg, 'ok');
        showToast('⚡ Direct LAN (' + ms + ' ms)');
        setTimeout(() => { try { fetchStatus(); } catch(_){} }, 600);
        return true;
      }
      if (lanRes && lanRes.status === 401){
        setCloudCmdStatus('ESP32 rejected APK login — update username/password in APK Direct LAN card.', 'err');
        showToast('ESP32 login rejected — check APK Settings');
        return false;
      }
    }
    const inferredSlot = slotKey || (
      payloadObj && payloadObj.action === 'setPowerMode' ? 'power-mode' :
      payloadObj && /^(addWifi|removeWifi|setPreferredWifi|setOpenFallback)$/.test(payloadObj.action) ? 'wifi-control' :
      payloadObj && payloadObj.action === 'otaUrl' ? 'ota-control' :
      payloadObj && (payloadObj.action === 'recomputeAnalytics' || payloadObj.action === 'refreshRollup') ? 'air-intel' :
      payloadObj && /^(setFirebaseConfig|setAdminCredentials|formatFs)$/.test(payloadObj.action) ? 'esp-settings' :
      payloadObj && /^(setTelemetry|resetTelemetry|setBatteryTrack|resetBatteryTrack|setStartVoltage|setWifiTrack|resetWifiTrack)$/.test(payloadObj.action) ? 'telemetry-control' :
      'home-actions'
    );
    const host = getHost();
    if (!host){
      setCloudCmdStatus('Set Firebase RTDB host on the Graphs tab first.', 'err');
      showToast('Set Firebase RTDB host on Graphs tab first');
      return false;
    }
    const hasSensitive = Object.keys(payloadObj || {}).some(k => SENSITIVE_PAYLOAD_KEYS.has(k) && payloadObj[k]);
    const espIsOffline = (lastDeviceOnline === false) && !forceNow;
    const id = String(Date.now()) + '_' + (++cmdSeqCounter);
    const job = {
      id: id,
      payload: Object.assign({}, payloadObj),
      displayPayload: sanitizePayloadForStorage(payloadObj),
      hasSensitive: hasSensitive,
      label: waitingMsg || ('Action: ' + (payloadObj.action || 'command')),
      slotKey: inferredSlot,
      stage: espIsOffline ? 'hold_offline' : 'queued',
      detail: espIsOffline
        ? 'ESP32 is offline — holding update until device reconnects'
        : 'Queued — waiting for earlier upload to finish…',
      createdAt: Date.now(),
      startedAt: null,
      finishedAt: null,
      durationMs: null
    };
    cmdQueue.push(job);
    persistCmdQueueAndHistory();
    renderCmdQueueSection();

    if (espIsOffline){
      showOfflineHoldPrompt(job);
      return true;
    }
    if (activeCmdJob){
      showToast('Queued (#' + cmdQueue.length + '): ' + job.label.replace(/…$/, ''));
      return true;
    }
    return processNextCmdQueue();
  }

  async function processNextCmdQueue(){
    if (activeCmdJob || !cmdQueue.length) return false;
    const nextIdx = cmdQueue.findIndex(j => j.stage === 'queued');
    if (nextIdx < 0) return false; // only hold_offline jobs waiting
    const host = getHost();
    if (!host) return false;

    activeCmdJob = cmdQueue.splice(nextIdx, 1)[0];
    activeCmdJob.startedAt = Date.now();
    activeCmdJob.startFwBuild = Number(
      (lastFetchedStatus && (lastFetchedStatus.fwBuild || (lastFetchedStatus.storage && lastFetchedStatus.storage.fwBuild))) || 0
    );
    activeCmdJob.startUptimeSec = Number(
      (lastFetchedStatus && (lastFetchedStatus.uptimeSec || (lastFetchedStatus.health && lastFetchedStatus.health.uptimeSec))) || 0
    );
    const procAction = (activeCmdJob.payload && activeCmdJob.payload.action) || '';
    const procSpec = getProcessSpec(procAction);
    const procEta = getProcessEtaInfo(procAction);
    applyProcessStepperLabels(procAction);
    activeCmdJob.stage = 'sending';
    activeCmdJob.detail = 'Uploading command to Firebase…';
    persistCmdQueueAndHistory();

    mountStepperIntoSlot(activeCmdJob.slotKey);
    if (cmdPollTimer){ clearInterval(cmdPollTimer); cmdPollTimer = null; }
    if (cmdClockTimer){ clearInterval(cmdClockTimer); cmdClockTimer = null; }

    pendingCmdId = activeCmdJob.id;
    pendingCmdStartMs = activeCmdJob.startedAt;
    pendingCmdLabel = activeCmdJob.label;
    updateCmdStepper('sending', activeCmdJob.detail);
    renderCmdQueueSection();
    setCloudCmdStatus('', '');

    cmdClockTimer = setInterval(() => {
      const elapsed = ((Date.now() - pendingCmdStartMs) / 1000).toFixed(1) + 's';
      const etaTxt = formatEtaShort(procEta.ms, procEta.learned);
      const tEl = document.getElementById('cmd-stepper-time');
      if (tEl && pendingCmdStartMs) tEl.textContent = elapsed + ' / ' + etaTxt;
      if (activeCmdJob){
        const liveMeta = document.querySelector('[data-cmd-job-id="' + activeCmdJob.id + '"] .cmd-q-meta');
        if (liveMeta) liveMeta.textContent = elapsed + ' · ' + formatFull(activeCmdJob.createdAt, true);
      }
    }, 250);

    try {
      const body = Object.assign({ id: activeCmdJob.id }, activeCmdJob.payload);
      const url = 'https://' + host + '/cmd.json' + getFbAuthParam();
      const res = await fetch(url, {
        method: 'PUT',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify(body),
        cache: 'no-store'
      });
      if (!res.ok){
        const errMsg = 'Upload to Firebase failed (HTTP ' + res.status + '). Add Firebase DB secret in Graphs → Spike Vault if needed.';
        updateCmdStepper('send_error', errMsg);
        setCloudCmdStatus(errMsg, 'err');
        finalizeActiveCmdJob('send_error', errMsg);
        return false;
      }
      activeCmdJob.stage = 'sent';
      activeCmdJob.detail = 'Uploaded to Firebase — waiting for ESP32 to pick it up (~5s)…';
      updateCmdStepper('sent', activeCmdJob.detail);
      renderCmdQueueSection();

      ensureStatusSse();
      const timeoutSec = procSpec.timeoutSec || 35;
      const pollMs = statusSseOpen ? 2000 : 800;
      const maxPolls = Math.ceil((timeoutSec * 1000) / pollMs);
      let polls = 0;
      cmdPollTimer = setInterval(() => {
        polls++;
        fetchStatus();
        if (polls >= maxPolls){
          if (procSpec.mode === 'ack_or_work' && activeCmdJob && activeCmdJob.orderReceivedAt){
            const okMsg = 'Order received by ESP32 — still finishing background upload to Firebase';
            updateCmdStepper('completed', okMsg);
            setCloudCmdStatus('✓ ' + okMsg, '');
            finalizeActiveCmdJob('completed', okMsg);
          } else {
            const timeoutMsg = 'Timed out waiting for "' + (procAction || 'command') + '" (' + timeoutSec + 's) — ESP32 may still finish applying.';
            updateCmdStepper('error', timeoutMsg);
            finalizeActiveCmdJob('timeout', timeoutMsg);
          }
        }
      }, pollMs);
      return true;
    } catch(err){
      const errMsg = 'Network error: ' + err.message;
      updateCmdStepper('send_error', errMsg);
      setCloudCmdStatus('Command error: ' + err.message, 'err');
      finalizeActiveCmdJob('send_error', errMsg);
      return false;
    }
  }

  let stagedPowerMode = null;
  function selectPowerMode(mode){
    stagedPowerMode = mode;
    document.querySelectorAll('#cloud-power-grid .power-opt').forEach(btn => {
      btn.classList.toggle('staged', btn.dataset.pm === mode);
    });
    const applyBtn = document.getElementById('btn-apply-power');
    if (applyBtn){
      const label = mode.charAt(0).toUpperCase() + mode.slice(1);
      applyBtn.textContent = 'Apply ' + label + ' Mode';
      applyBtn.disabled = false;
    }
  }
  function applyStagedPowerMode(){
    const mode = stagedPowerMode || lastKnownPowerMode || 'normal';
    cloudSetPowerMode(mode);
  }
  function cloudSetPowerMode(mode){
    stagedPowerMode = mode;
    sendCloudCommand({ action: 'setPowerMode', mode: mode }, 'Switching ESP32 to ' + mode + ' mode…', 'power-mode');
  }

  function cloudAddWifi(){
    const ssid = (document.getElementById('cw-ssid').value || '').trim();
    const pass = document.getElementById('cw-pass').value || '';
    const ip   = (document.getElementById('cw-ip')?.value || '').trim();
    const gw   = (document.getElementById('cw-gw')?.value || '').trim();
    const sn   = (document.getElementById('cw-sn')?.value || '').trim();
    const dns  = (document.getElementById('cw-dns')?.value || '').trim();
    if (!ssid){ setCloudCmdStatus('Enter a WiFi SSID first.', 'err'); showToast('Enter a WiFi SSID first'); return; }
    const payload = { action: 'addWifi', ssid: ssid, password: pass };
    if (ip) payload.ip = ip;
    if (gw) payload.gateway = gw;
    if (sn) payload.subnet = sn;
    if (dns) payload.dns = dns;
    sendCloudCommand(payload, 'Saving WiFi "' + ssid + '" to ESP32…', 'wifi-control');
    ['cw-ssid', 'cw-pass', 'cw-ip', 'cw-gw', 'cw-sn', 'cw-dns'].forEach(id => {
      const el = document.getElementById(id);
      if (el) el.value = '';
    });
  }

  function cloudToggleOpenFallback(){
    const nextEn = !window._lastOpenFallbackOn;
    sendCloudCommand(
      { action: 'setOpenFallback', enabled: nextEn ? '1' : '0' },
      nextEn ? 'Enabling Open-WiFi auto-fallback…' : 'Disabling Open-WiFi auto-fallback…',
      'wifi-control'
    );
  }

  function cloudSyncFirebaseToEsp(clearAuth){
    const hostInput = (document.getElementById('cw-fb-host')?.value || '').trim();
    const authInput = (document.getElementById('cw-fb-auth')?.value || '').trim();
    const targetHost = hostInput || getHost();
    if (!targetHost){ showToast('Enter a Firebase RTDB host first'); return; }
    if (!clearAuth && !authInput && !confirm('No auth secret entered — sync host "' + targetHost + '" without changing ESP32 auth token?')) return;
    if (clearAuth && !confirm('Clear the Firebase auth secret on the ESP32?')) return;

    const payload = { action: 'setFirebaseConfig', host: targetHost };
    if (clearAuth) payload.clearAuth = '1';
    else if (authInput) payload.auth = authInput;

    // Send command using CURRENT local auth first so Firebase accepts /cmd.json before switching local token
    Promise.resolve(sendCloudCommand(payload, clearAuth ? 'Clearing ESP32 Firebase auth…' : 'Syncing Firebase config to ESP32…', 'esp-settings'))
      .then((ok) => {
        if (ok === false) return;
        if (!clearAuth && authInput){
          const appAuthEl = document.getElementById('fb-auth-secret');
          if (appAuthEl){ appAuthEl.value = authInput; }
          try { localStorage.setItem(FB_AUTH_LS, authInput); } catch(e) {}
        }
      });
    const authBox = document.getElementById('cw-fb-auth');
    if (authBox) authBox.value = '';
  }

  function cloudUpdateAdminCreds(){
    const user = (document.getElementById('cw-adm-user')?.value || '').trim();
    const pass = document.getElementById('cw-adm-pass')?.value || '';
    if (!user || user.length > 64){ showToast('Username must be 1–64 chars'); return; }
    if (pass.length < 8 || pass.length > 64){ showToast('Password must be 8–64 chars'); return; }
    sendCloudCommand({ action: 'setAdminCredentials', user: user, pass: pass }, 'Updating ESP32 admin login…', 'esp-settings');
    const pEl = document.getElementById('cw-adm-pass');
    if (pEl) pEl.value = '';
  }

  function cloudFlashCustomOta(){
    const url = (document.getElementById('cw-custom-ota-url')?.value || '').trim();
    if (!url.startsWith('https://')){ showToast('OTA URL must start with https://'); return; }
    if (!confirm('Flash custom firmware from:\n' + url + '\n\nProceed?')) return;
    sendCloudCommand({ action: 'otaUrl', url: url }, 'Flashing custom OTA binary…', 'ota-control');
  }

  function cloudFormatFs(){
    if (!confirm('WARNING: Format ESP32 LittleFS? This erases the offline reading queue and saved WiFi file, then reboots.')) return;
    if (!confirm('Are you sure? The ESP32 will fall back to default WiFi credentials after reboot.')) return;
    sendCloudCommand({ action: 'formatFs' }, 'Formatting ESP32 LittleFS…', 'esp-settings');
  }

  function cloudRemoveWifi(ssid){
    if (!confirm('Remove saved WiFi "' + ssid + '" from the ESP32?')) return;
    sendCloudCommand({ action: 'removeWifi', ssid: ssid }, 'Removing "' + ssid + '"…');
  }

  function cloudSetPreferredWifi(ssid){
    sendCloudCommand({ action: 'setPreferredWifi', ssid: ssid }, ssid ? ('Setting Preferred WiFi to "' + ssid + '"…') : 'Clearing Preferred WiFi…');
  }

  function cloudFlashLatestOta(){
    if (!latestBinUrl) return;
    if (!confirm('Tell the ESP32 to download and flash the latest firmware over the cloud now?')) return;
    sendCloudCommand({ action: 'otaUrl', url: latestBinUrl }, 'Triggering remote Cloud OTA flash (~20–30s)…');
  }

  function confirmCloudReboot(){
    if (!confirm('Reboot the ESP32 remotely now?')) return;
    sendCloudCommand({ action: 'reboot' }, 'Sending reboot command to ESP32…');
  }

  async function fetchStatus(){
    fetchC3Status();
    const host = getHost();
    const dashMsg = document.getElementById('dash-msg');
    if (!host){
      dashMsg.textContent = 'Enter a Firebase RTDB host on the Graphs tab first.';
      return;
    }
    try{
      const res = await fetch(appendAuthParam('https://' + host + '/status.json'), { cache: 'no-store' });
      if (!res.ok) throw new Error('HTTP ' + res.status);
      const status = await res.json();
      if (!status || !status.ip){
        dashMsg.textContent = 'No status published yet -- the device publishes this on every (re)connect, so it should appear shortly after it\'s next online.';
        return;
      }
      lastFetchedStatus = status;
      renderStatusUi();
    } catch(err){
      lastKnownDeviceIp = '';
      document.getElementById('dash-links').innerHTML = '';
      updateOtaButtons();
      dashMsg.textContent = 'Could not reach status.json (' + err.message + '). Check the Firebase host on the Graphs tab, and that the device has published at least once.';
    }
  }


  // ---------- Live Firebase SSE Stream for /status.json (instant ACK & status push) ----------
  let statusSse = null;
  let statusSseHost = '';
  let statusSseOpen = false;
  let statusSseReconnectTimer = null;

  function stopStatusSse(){
    if (statusSseReconnectTimer){ clearTimeout(statusSseReconnectTimer); statusSseReconnectTimer = null; }
    if (statusSse){
      try { statusSse.close(); } catch(e) {}
      statusSse = null;
    }
    statusSseOpen = false;
    statusSseHost = '';
  }

  function applyStatusSsePatch(path, data){
    if (path === '/' || !path){
      if (data && typeof data === 'object' && data.ip){
        lastFetchedStatus = data;
      if (typeof syncChaosAutoCheckbox === 'function') syncChaosAutoCheckbox(data);
        renderStatusUi();
      }
      return;
    }
    if (!lastFetchedStatus || typeof lastFetchedStatus !== 'object') return;
    const parts = path.replace(/^\/+/, '').split('/').filter(Boolean);
    if (!parts.length) return;
    let cur = lastFetchedStatus;
    for (let i = 0; i < parts.length - 1; i++){
      if (!cur[parts[i]] || typeof cur[parts[i]] !== 'object') cur[parts[i]] = {};
      cur = cur[parts[i]];
    }
    cur[parts[parts.length - 1]] = data;
    renderStatusUi();
  }

  function ensureStatusSse(){
    if (typeof EventSource === 'undefined' || document.hidden) return;
    const host = getHost();
    if (!host){ stopStatusSse(); return; }
    if (statusSse && statusSseHost === host && statusSse.readyState !== 2) return;
    stopStatusSse();
    statusSseHost = host;
    try {
      const url = appendAuthParam('https://' + host + '/status.json');
      const es = new EventSource(url);
      statusSse = es;
      es.onopen = () => { statusSseOpen = true; };
      es.addEventListener('put', (ev) => {
        statusSseOpen = true;
        try {
          const msg = JSON.parse(ev.data);
          if (msg) applyStatusSsePatch(msg.path, msg.data);
        } catch(e) {}
      });
      es.addEventListener('patch', (ev) => {
        statusSseOpen = true;
        try {
          const msg = JSON.parse(ev.data);
          if (msg && msg.data && typeof msg.data === 'object'){
            if (msg.path === '/' || !msg.path){
              if (!lastFetchedStatus) lastFetchedStatus = {};
              Object.assign(lastFetchedStatus, msg.data);
              renderStatusUi();
            } else {
              applyStatusSsePatch(msg.path, msg.data);
            }
          }
        } catch(e) {}
      });
      es.onerror = () => {
        statusSseOpen = false;
        try { es.close(); } catch(e) {}
        if (statusSse === es) statusSse = null;
        if (!document.hidden && !statusSseReconnectTimer){
          statusSseReconnectTimer = setTimeout(() => {
            statusSseReconnectTimer = null;
            ensureStatusSse();
          }, 5000);
        }
      };
    } catch(e) {
      statusSseOpen = false;
    }
  }

  document.addEventListener('visibilitychange', () => {
    if (document.hidden) stopStatusSse();
    else ensureStatusSse();
  });
  setTimeout(ensureStatusSse, 800);

  setTimeout(() => { fetchCloudProcessTimings(); }, 1800);
