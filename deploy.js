/* VERSION RULE: Bump the app version by +1 (e.g. 4.0.1 -> 4.0.2 across app-version.json, ui.js, index.html, sw.js, build.gradle.kts) on EVERY edit, even a single line or word change. */
// Room Logger — One-Click Repo Zip Deployer & GitHub Actions Monitor (v3.24.1)
// Features Git SHA-1 diff-only uploads, gentle concurrency (2 at a time), and 3x auto-retry with backoff.
(function(){
  const LS_REPO = 'rl_gh_repo_v1';
  const LS_BRANCH = 'rl_gh_branch_v1';
  const LS_PAT = 'rl_gh_pat_v1';
  const LS_JOB = 'rl_deploy_job_v1';
  let pollTimer = null;

  function loadJob(){
    try { return JSON.parse(localStorage.getItem(LS_JOB) || 'null'); } catch(e){ return null; }
  }
  function saveJob(job){
    try { localStorage.setItem(LS_JOB, JSON.stringify(job)); } catch(e){}
    try {
      const host = (typeof getHost === 'function') ? getHost() : '';
      if (host && typeof appendAuthParam === 'function'){
        const safe = Object.assign({}, job);
        fetch(appendAuthParam('https://' + host + '/deployStatus.json'), {
          method: 'PUT',
          headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify(safe)
        }).catch(() => {});
      }
    } catch(e){}
  }

  function getGhConfig(){
    const repoEl = document.getElementById('gh-repo-input');
    const brEl = document.getElementById('gh-branch-input');
    const patEl = document.getElementById('gh-pat-input');
    const repo = (repoEl ? repoEl.value.trim() : '') || localStorage.getItem(LS_REPO) || 'metro-pencil/Fetch';
    const branch = (brEl ? brEl.value.trim() : '') || localStorage.getItem(LS_BRANCH) || 'main';
    const pat = (patEl ? patEl.value.trim() : '') || localStorage.getItem(LS_PAT) || '';
    try {
      localStorage.setItem(LS_REPO, repo);
      localStorage.setItem(LS_BRANCH, branch);
      if (pat) localStorage.setItem(LS_PAT, pat);
    } catch(e){}
    return { repo, branch, pat };
  }

  function ghHeaders(pat){
    const h = { 'Accept': 'application/vnd.github+json', 'X-GitHub-Api-Version': '2022-11-28' };
    if (pat) h['Authorization'] = 'Bearer ' + pat;
    return h;
  }

  async function sleepMs(ms){ return new Promise(r => setTimeout(r, ms)); }

  // Resilient fetch with 3x exponential backoff for mobile TLS drops / GitHub secondary rate limits
  async function ghFetchRetry(url, opts, label){
    let lastErr = null;
    for (let attempt = 1; attempt <= 3; attempt++){
      try {
        const res = await fetch(url, opts);
        if (res.ok) return res;
        if ((res.status === 429 || res.status >= 500) && attempt < 3){
          await sleepMs(1200 * attempt);
          continue;
        }
        return res;
      } catch(err){
        lastErr = err;
        if (attempt < 3){
          await sleepMs(1200 * attempt);
          continue;
        }
      }
    }
    throw new Error((label ? (label + ': ') : '') + (lastErr ? lastErr.message : 'Network error'));
  }

  // Exact Git blob SHA-1 ("blob <len>\0" + raw bytes) for zero-upload diffing against repo tree!
  async function gitBlobSha1Hex(bytes){
    const header = new TextEncoder().encode('blob ' + bytes.length + '\0');
    const combined = new Uint8Array(header.length + bytes.length);
    combined.set(header, 0);
    combined.set(bytes, header.length);
    if (!window.crypto || !crypto.subtle) {
      throw new Error('SHA-1 requires HTTPS (open the GitHub Pages URL instead of plain HTTP)');
    }
    const buf = await crypto.subtle.digest('SHA-1', combined);
    return Array.from(new Uint8Array(buf)).map(b => b.toString(16).padStart(2, '0')).join('');
  }

  function uint8ToBase64(bytes){
    let bin = '';
    const chunk = 0x8000;
    for (let i = 0; i < bytes.length; i += chunk){
      bin += String.fromCharCode.apply(null, bytes.subarray(i, i + chunk));
    }
    return btoa(bin);
  }

  function isTextPath(p){
    return /\.(html?|css|js|json|ino|csv|md|txt|yml|yaml|svg)$/i.test(p) || p.endsWith('.gitignore');
  }

  function checkCppBraces(src){
    let depth = 0, i = 0, n = src.length;
    let inStr = false, inChr = false, inLc = false, inBc = false;
    while (i < n){
      const c = src[i], nxt = i + 1 < n ? src[i + 1] : '';
      if (inLc){ if (c === '\n') inLc = false; }
      else if (inBc){ if (c === '*' && nxt === '/'){ inBc = false; i++; } }
      else if (inStr){ if (c === '\\') i++; else if (c === '"') inStr = false; }
      else if (inChr){ if (c === '\\') i++; else if (c === "'") inChr = false; }
      else {
        if (c === '/' && nxt === '/'){ inLc = true; i++; }
        else if (c === '/' && nxt === '*'){ inBc = true; i++; }
        else if (c === 'R' && nxt === '"'){
          const openP = src.indexOf('(', i + 2);
          if (openP > i + 1 && openP - (i + 2) <= 16){
            const delim = ')' + src.slice(i + 2, openP) + '"';
            const closeP = src.indexOf(delim, openP + 1);
            if (closeP >= 0){ i = closeP + delim.length - 1; i++; continue; }
          }
        }
        else if (c === '"') inStr = true;
        else if (c === "'") inChr = true;
        else if (c === '{') depth++;
        else if (c === '}') depth--;
      }
      i++;
    }
    return depth;
  }

  function renderDeployStatus(job){
    const pill = document.getElementById('deploy-status-pill');
    const box = document.getElementById('deploy-status-box');
    if (!box) return;
    if (!job){
      if (pill){ pill.textContent = 'Ready'; pill.className = 'status-pill'; }
      box.innerHTML = '<div class="ota-meta" style="margin:0;">Select a Room Logger <code>.zip</code> file to unzip, sanity-test, and replace changed files in your GitHub repo in one atomic commit.</div>';
      return;
    }

    if (pill){
      if (job.stage === 'error'){ pill.textContent = 'Error'; pill.className = 'status-pill err'; }
      else if (job.stage === 'done'){ pill.textContent = 'Uploaded'; pill.className = 'status-pill ok'; }
      else { pill.textContent = 'Working…'; pill.className = 'status-pill warn'; }
    }

    const inoBadge = job.inoChanged === true
      ? '<span class="status-pill warn">room_logger.ino CHANGED</span>'
      : (job.inoChanged === false ? '<span class="status-pill ok">room_logger.ino UNCHANGED</span>' : '<span class="minimal-pill-hint">Firmware check pending</span>');
    const c3Badge = job.c3InoChanged === true
      ? ' <span class="status-pill warn">c3_node.ino CHANGED</span>'
      : '';

    let actionHtml = '<span class="minimal-pill-hint">Waiting for status…</span>';
    if (job.actionRun && job.actionRun.head_sha === job.commitSha){
      const r = job.actionRun;
      const cls = r.conclusion === 'success' ? 'ok' : ((r.conclusion === 'failure' || r.conclusion === 'cancelled' || r.conclusion === 'timed_out') ? 'err' : 'warn');
      const stTxt = r.conclusion ? (r.status + ' · ' + r.conclusion.toUpperCase()) : String(r.status || 'queued').toUpperCase();
      actionHtml = '<span class="status-pill ' + cls + '">' + escapeHtml(stTxt) + '</span> ' +
        (r.name ? ('<b>' + escapeHtml(r.name) + '</b> ') : '') +
        (r.html_url ? ('<a href="' + escapeHtml(r.html_url) + '" target="_blank" rel="noopener" style="color:var(--accent);text-decoration:underline;">Open Action</a>') : '') +
        (job.otaAutoQueued ? ' <span class="status-pill ok">OTA QUEUED FOR ESP32</span>' : '') +
        (r.errorDetail ? ('<div class="hw-ev-cause" style="color:var(--err,#f87171);margin-top:4px;">' + escapeHtml(r.errorDetail) + '</div>') : '');
    } else if (job.inoChanged === false && job.stage === 'done'){
      actionHtml = '<span class="status-pill ok">SKIPPED</span> <span class="minimal-pill-hint">No firmware change — ESP32 build not triggered (GitHub Pages updates automatically)</span>';
    } else if (job.inoChanged === true && job.stage === 'done'){
      actionHtml = '<span class="status-pill warn">QUEUED</span> <span class="minimal-pill-hint">Waiting for GitHub Actions to pick up commit <code>' + escapeHtml((job.commitSha || '').slice(0, 7)) + '</code>…</span>';
    }

    const checksHtml = (job.sanityChecks && job.sanityChecks.length)
      ? '<div class="ota-meta" style="margin:6px 0 0;">Sanity tests: ' + job.sanityChecks.map(c => escapeHtml(c)).join(' · ') + '</div>'
      : '';

    const errHtml = job.error
      ? '<div class="hw-ev-cause" style="color:var(--err,#f87171);margin-top:6px;">Error: ' + escapeHtml(job.error) + '</div>'
      : '';

    const whenStr = job.updatedAt ? new Date(job.updatedAt).toLocaleTimeString() : '—';
    let c3ActionHtml = '';
    if (job.c3ActionRun && job.c3ActionRun.head_sha === job.commitSha){
      const cr = job.c3ActionRun;
      const ccls = cr.conclusion === 'success' ? 'ok' : ((cr.conclusion === 'failure' || cr.conclusion === 'cancelled' || cr.conclusion === 'timed_out') ? 'err' : 'warn');
      const cst = cr.conclusion ? (cr.status + ' · ' + cr.conclusion.toUpperCase()) : String(cr.status || 'queued').toUpperCase();
      c3ActionHtml = '<div style="margin-top:6px;font-size:12px;"><b>C3 Actions:</b> ' +
        '<span class="status-pill ' + ccls + '">' + escapeHtml(cst) + '</span> ' +
        (cr.html_url ? ('<a href="' + escapeHtml(cr.html_url) + '" target="_blank" rel="noopener" style="color:var(--accent);text-decoration:underline;">Open C3 Action</a>') : '') +
        (job.c3OtaAutoQueued ? ' <span class="status-pill ok">C3 OTA QUEUED VIA HUB</span>' : '') +
        (cr.errorDetail ? ('<div class="hw-ev-cause" style="color:var(--err,#f87171);margin-top:4px;">' + escapeHtml(cr.errorDetail) + '</div>') : '') +
        '</div>';
    } else if (job.c3InoChanged === true && job.stage === 'done'){
      c3ActionHtml = '<div style="margin-top:6px;font-size:12px;"><b>C3 Actions:</b> <span class="status-pill warn">QUEUED</span> <span class="minimal-pill-hint">Waiting for C3 firmware build…</span></div>';
    }
    const c3PushBtn = job.repo
      ? '<div style="margin-top:8px;"><button type="button" class="btn-ghost" style="font-size:11px;padding:4px 10px;" onclick="window.queueC3CloudOta && window.queueC3CloudOta()">Push Latest C3 Firmware (Cloud OTA)</button></div>'
      : '';

    box.innerHTML =
      '<div class="hw-ev-row">' +
        '<div class="hw-ev-head"><span class="hw-ev-dev">' + escapeHtml(job.version ? ('v' + job.version) : (job.fileName || 'Deploy')) + '</span>' +
        inoBadge + c3Badge +
        '<span class="hw-ev-time">' + escapeHtml(whenStr) + '</span></div>' +
        '<div class="hw-ev-cause">' + escapeHtml(job.message || '') + (job.commitSha ? (' · Commit <code>' + escapeHtml(job.commitSha.slice(0, 7)) + '</code>') : '') + '</div>' +
        checksHtml + errHtml +
        '<div style="margin-top:8px;font-size:12px;"><b>Actions Tab:</b> ' + actionHtml + '</div>' +
        c3ActionHtml + c3PushBtn +
      '</div>';
  }

  async function queueC3OtaCommand(job, manual){
    const host = (typeof getHost === 'function') ? getHost() : '';
    if (!host || typeof appendAuthParam !== 'function'){
      if (manual && typeof showToast === 'function') showToast('Configure Firebase host first');
      return false;
    }
    const cfg = getGhConfig();
    const repo = (job && job.repo) || cfg.repo;
    const branch = (job && job.branch) || cfg.branch || 'main';
    if (!repo){
      if (manual && typeof showToast === 'function') showToast('Configure GitHub repo first');
      return false;
    }
    const rawUrl = 'https://raw.githubusercontent.com/' + repo + '/' + branch + '/firmware/c3_latest.bin';
    let targetBuild = 0, version = '';
    try {
      const vr = await fetch('https://raw.githubusercontent.com/' + repo + '/' + branch + '/firmware/c3_version.json?_=' + Date.now(), { cache: 'no-store' });
      if (vr.ok){
        const vj = await vr.json();
        targetBuild = Number(vj.build || 0);
        version = String(vj.version || '');
      }
    } catch(e){}
    const cmdId = 'auto_c3_ota_pwa_' + (targetBuild || 'latest') + '_' + String(Date.now()).slice(-6);
    const payload = { id: cmdId, action: 'c3OtaUrl', url: rawUrl, targetBuild, version, source: manual ? 'pwa_manual_c3_ota' : 'pwa_auto_c3_ota', ts: Date.now() };
    try {
      // Direct C3 Wi-Fi pull (/c3Cmd.json only — avoids dual-path race with Hub ESP-NOW relay)
      const c3Res = await fetch(appendAuthParam('https://' + host + '/c3Cmd.json'), {
        method: 'PUT',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify(payload)
      });
      if (c3Res.ok) {
        if (job) { job.c3OtaAutoQueued = true; saveJob(job); renderDeployStatus(job); }
        if (manual && typeof showToast === 'function') showToast('Direct C3 Wi-Fi OTA queued (/c3Cmd.json)!');
        return true;
      }
      return false;
    } catch(e) { return false; }
  }

  window.queueC3CloudOta = function(){ return queueC3OtaCommand(loadJob(), true); };

  async function pollDeployActions(manual){
    const job = loadJob();
    if (!job || !job.repo || !job.commitSha){
      if (manual && typeof showToast === 'function') showToast('No recent deploy commit to check');
      return;
    }
    const cfg = getGhConfig();
    try {
      const res = await ghFetchRetry('https://api.github.com/repos/' + job.repo + '/actions/runs?per_page=30&_=' + Date.now(), {
        headers: ghHeaders(cfg.pat), cache: 'no-store'
      }, 'Actions API');
      if (!res.ok) throw new Error('Actions API HTTP ' + res.status);
      const data = await res.json();
      const runs = Array.isArray(data.workflow_runs) ? data.workflow_runs : [];
      const isC3Run = r => (String(r.name || '').toLowerCase().includes('c3') || String(r.path || '').toLowerCase().includes('build-c3'));
      const match = runs.find(r => r.head_sha === job.commitSha && !isC3Run(r)) || null;
      const c3Match = runs.find(r => r.head_sha === job.commitSha && isC3Run(r)) || null;
      if (match){
        let errorDetail = '';
        if (match.conclusion && match.conclusion !== 'success' && cfg.pat){
          try {
            const jr = await ghFetchRetry(match.jobs_url, { headers: ghHeaders(cfg.pat), cache: 'no-store' }, 'Jobs API');
            if (jr.ok){
              const jd = await jr.json();
              const badJob = (jd.jobs || []).find(j => j.conclusion && j.conclusion !== 'success');
              if (badJob){
                const badStep = (badJob.steps || []).find(s => s.conclusion && s.conclusion !== 'success');
                errorDetail = badJob.name + (badStep ? (' → failed at "' + badStep.name + '"') : ' failed');
              }
            }
          } catch(e){}
        }
        job.actionRun = {
          id: match.id, name: match.name, status: match.status,
          conclusion: match.conclusion, html_url: match.html_url,
          head_sha: match.head_sha, errorDetail
        };
        if (match.status === 'completed' && match.conclusion === 'success' && job.inoChanged === true && !job.otaAutoQueued){
          const host = (typeof getHost === 'function') ? getHost() : '';
          if (host && typeof appendAuthParam === 'function'){
            const shortSha = (job.commitSha || '').slice(0, 7) || String(Date.now());
            const cmdId = 'auto_ota_pwa_' + shortSha;
            const rawUrl = 'https://raw.githubusercontent.com/' + job.repo + '/' + (job.branch || 'main') + '/firmware/latest.bin';
            let targetBuild = 0, fwVersion = job.version || '';
            try {
              const vr = await fetch('https://raw.githubusercontent.com/' + job.repo + '/' + (job.branch || 'main') + '/firmware/version.json?_=' + Date.now(), { cache: 'no-store' });
              if (vr.ok){ const vj = await vr.json(); targetBuild = Number(vj.build || 0); if (vj.version) fwVersion = String(vj.version); }
            } catch(e){}
            const otaPayload = { id: cmdId, action: 'otaUrl', url: rawUrl, targetBuild, version: fwVersion, source: 'pwa_auto_ota', ts: Date.now() };
            fetch(appendAuthParam('https://' + host + '/cmdQueue/' + encodeURIComponent(cmdId) + '.json'), {
              method: 'PUT',
              headers: { 'Content-Type': 'application/json' },
              body: JSON.stringify(otaPayload)
            }).then(r => {
              if (r.ok){
                job.otaAutoQueued = true;
                saveJob(job);
                renderDeployStatus(job);
                if (typeof showToast === 'function') showToast('Build succeeded — OTA auto-queued to ESP32!');
              }
            }).catch(() => {});
          }
        }
      }
      if (c3Match){
        let c3Err = '';
        if (c3Match.conclusion && c3Match.conclusion !== 'success' && cfg.pat){
          try {
            const jr = await ghFetchRetry(c3Match.jobs_url, { headers: ghHeaders(cfg.pat), cache: 'no-store' }, 'C3 Jobs API');
            if (jr.ok){
              const jd = await jr.json();
              const badJob = (jd.jobs || []).find(j => j.conclusion && j.conclusion !== 'success');
              if (badJob){
                const badStep = (badJob.steps || []).find(s => s.conclusion && s.conclusion !== 'success');
                c3Err = badJob.name + (badStep ? (' → failed at "' + badStep.name + '"') : ' failed');
              }
            }
          } catch(e){}
        }
        job.c3ActionRun = {
          id: c3Match.id, name: c3Match.name, status: c3Match.status,
          conclusion: c3Match.conclusion, html_url: c3Match.html_url,
          head_sha: c3Match.head_sha, errorDetail: c3Err
        };
        const hubDoneOrSkipped = (job.inoChanged !== true) || (match && match.status === 'completed');
        if (c3Match.status === 'completed' && c3Match.conclusion === 'success' && !job.c3OtaAutoQueued && hubDoneOrSkipped){
          await queueC3OtaCommand(job, false);
        }
      }
      if (match || c3Match){
        job.updatedAt = Date.now();
        saveJob(job);
        renderDeployStatus(job);
        const hubDone = (job.inoChanged !== true) || (match && match.status === 'completed');
        const c3Done  = (job.c3InoChanged !== true) || (c3Match && c3Match.status === 'completed');
        if (hubDone && c3Done && pollTimer){ clearInterval(pollTimer); pollTimer = null; }
      } else if (job.inoChanged === false && job.c3InoChanged !== true){
        if (pollTimer){ clearInterval(pollTimer); pollTimer = null; }
        renderDeployStatus(job);
      }
      if (manual && typeof showToast === 'function'){
        showToast(match ? ('Actions: ' + (match.conclusion || match.status)) : (job.inoChanged === false ? 'No firmware build triggered (room_logger.ino unchanged)' : 'Waiting for GitHub Actions run to appear…'));
      }
    } catch(err){
      if (manual && typeof showToast === 'function') showToast('Actions check failed: ' + err.message);
    }
  }

  function startActionPolling(){
    if (pollTimer) clearInterval(pollTimer);
    pollDeployActions(false);
    let ticks = 0;
    pollTimer = setInterval(() => {
      ticks++;
      const j = loadJob();
      const hubDone = !j || (j.inoChanged !== true) || (j.actionRun && j.actionRun.head_sha === j.commitSha && j.actionRun.status === 'completed');
      const c3Done  = !j || (j.c3InoChanged !== true) || (j.c3ActionRun && j.c3ActionRun.head_sha === j.commitSha && j.c3ActionRun.status === 'completed');
      if (!j || ticks > 60 || (hubDone && c3Done)){
        clearInterval(pollTimer); pollTimer = null; return;
      }
      if (j.inoChanged === false && j.c3InoChanged !== true && ticks >= 2){ clearInterval(pollTimer); pollTimer = null; return; }
      pollDeployActions(false);
    }, 6000);
  }

  async function runOneClickRepoDeploy(){
    const fileInp = document.getElementById('gh-zip-input');
    const btn = document.getElementById('btn-gh-deploy');
    if (!fileInp || !fileInp.files || !fileInp.files.length){
      if (typeof showToast === 'function') showToast('Pick a .zip file first');
      return;
    }
    if (typeof JSZip === 'undefined'){
      if (typeof showToast === 'function') showToast('JSZip library still loading — retry in 2s');
      return;
    }
    const cfg = getGhConfig();
    if (!cfg.repo || !cfg.repo.includes('/')){ if (typeof showToast === 'function') showToast('Enter GitHub repo as owner/repo'); return; }
    if (!cfg.pat){ if (typeof showToast === 'function') showToast('Enter your GitHub Personal Access Token (repo scope)'); return; }

    const file = fileInp.files[0];
    if (btn){ btn.disabled = true; btn.textContent = 'Testing & Deploying…'; }
    const job = {
      repo: cfg.repo, branch: cfg.branch, fileName: file.name,
      stage: 'working', message: 'Unzipping ' + file.name + '…',
      sanityChecks: [], inoChanged: null, commitSha: '', actionRun: null, updatedAt: Date.now()
    };
    saveJob(job);
    renderDeployStatus(job);

    try {
      // 1. Unzip in browser
      const zip = await JSZip.loadAsync(file);
      const rawEntries = [];
      zip.forEach((relPath, entry) => {
        if (entry.dir) return;
        if (relPath.startsWith('__MACOSX/') || relPath.includes('/.DS_Store') || relPath === '.DS_Store') return;
        rawEntries.push({ relPath, entry });
      });
      if (!rawEntries.length) throw new Error('Zip archive is empty');

      const firstSegs = new Set(rawEntries.map(e => e.relPath.split('/')[0]));
      let stripPrefix = '';
      if (firstSegs.size === 1){
        const only = Array.from(firstSegs)[0];
        if (only !== 'room_logger' && only !== '.github' && rawEntries.every(e => e.relPath.startsWith(only + '/'))){
          stripPrefix = only + '/';
        }
      }

      const files = [];
      for (const item of rawEntries){
        const cleanPath = stripPrefix ? item.relPath.slice(stripPrefix.length) : item.relPath;
        if (!cleanPath) continue;
        const bytes = await item.entry.async('uint8array');
        const text = isTextPath(cleanPath) ? new TextDecoder('utf-8').decode(bytes) : null;
        const gitSha = await gitBlobSha1Hex(bytes);
        files.push({ path: cleanPath, bytes, text, gitSha });
      }

      // 2. Sanity Tests
      job.message = 'Running sanity tests on ' + files.length + ' files…';
      renderDeployStatus(job);

      const byPath = {};
      files.forEach(f => { byPath[f.path] = f; });
      const required = ['index.html', 'app-version.json', 'ui.js', 'sw.js', 'recovery.js', 'deploy.js'];
      const missing = required.filter(r => !byPath[r]);
      if (missing.length) throw new Error('Missing required files: ' + missing.join(', '));

      const verObj = JSON.parse(byPath['app-version.json'].text);
      const zipVer = String(verObj.version || '');
      if (!zipVer) throw new Error('app-version.json missing version field');
      job.version = zipVer;

      if (byPath['manifest.json']){
        try { JSON.parse(byPath['manifest.json'].text); }
        catch(e){ throw new Error('manifest.json invalid JSON: ' + e.message); }
      }
      if (!byPath['ui.js'].text.includes("'" + zipVer + "'") && !byPath['ui.js'].text.includes('"' + zipVer + '"')){
        throw new Error('ui.js APP_VERSION does not match app-version.json (' + zipVer + ')');
      }
      job.sanityChecks.push('Core files & v' + zipVer + ' OK');

      let jsCount = 0;
      for (const f of files){
        if (f.path.endsWith('.js')){
          try { new Function(f.text); }
          catch(e){ throw new Error('JS syntax error in ' + f.path + ': ' + e.message); }
          jsCount++;
        }
      }
      job.sanityChecks.push(jsCount + ' JS files syntax OK');

      if (byPath['room_logger/room_logger.ino']){
        const inoTxt = byPath['room_logger/room_logger.ino'].text;
        const braceDiff = checkCppBraces(inoTxt);
        if (braceDiff !== 0) throw new Error('room_logger.ino brace mismatch (depth=' + braceDiff + ')');
        if (inoTxt.includes('esp_task_wdt_reset') && !inoTxt.includes('esp_task_wdt.h')){
          throw new Error('room_logger.ino calls esp_task_wdt_reset without #include <esp_task_wdt.h>');
        }
        job.sanityChecks.push('room_logger.ino braces OK');
      }

      // 3. Fetch HEAD & live repo tree in 3 small GETs (for exact SHA-1 diffing!)
      job.message = 'Comparing ' + files.length + ' files against ' + cfg.repo + '@' + cfg.branch + '…';
      renderDeployStatus(job);

      const refRes = await ghFetchRetry('https://api.github.com/repos/' + cfg.repo + '/git/ref/heads/' + encodeURIComponent(cfg.branch), {
        headers: ghHeaders(cfg.pat), cache: 'no-store'
      }, 'Branch lookup');
      if (!refRes.ok) throw new Error('GitHub branch lookup failed (HTTP ' + refRes.status + ')');
      const baseCommitSha = (await refRes.json()).object.sha;

      const commitRes = await ghFetchRetry('https://api.github.com/repos/' + cfg.repo + '/git/commits/' + baseCommitSha, {
        headers: ghHeaders(cfg.pat), cache: 'no-store'
      }, 'Base commit lookup');
      if (!commitRes.ok) throw new Error('Base commit lookup failed (HTTP ' + commitRes.status + ')');
      const baseTreeSha = (await commitRes.json()).tree.sha;

      const remoteTreeMap = {};
      try {
        const trRes = await ghFetchRetry('https://api.github.com/repos/' + cfg.repo + '/git/trees/' + baseTreeSha + '?recursive=1', {
          headers: ghHeaders(cfg.pat), cache: 'no-store'
        }, 'Repo tree diff');
        if (trRes.ok){
          const trData = await trRes.json();
          for (const entry of (trData.tree || [])){
            if (entry.type === 'blob') remoteTreeMap[entry.path] = entry.sha;
          }
        }
      } catch(e){}

      // Detect room_logger.ino change & filter to ONLY changed/new files!
      if (byPath['room_logger/room_logger.ino']){
        const liveInoSha = remoteTreeMap['room_logger/room_logger.ino'];
        job.inoChanged = liveInoSha ? (liveInoSha !== byPath['room_logger/room_logger.ino'].gitSha) : true;
      }
      if (byPath['c3_node/c3_node.ino']){
        const liveC3Sha = remoteTreeMap['c3_node/c3_node.ino'];
        job.c3InoChanged = liveC3Sha ? (liveC3Sha !== byPath['c3_node/c3_node.ino'].gitSha) : true;
      }

      const filesToUpload = files.filter(f => {
        const liveSha = remoteTreeMap[f.path];
        return !liveSha || liveSha !== f.gitSha;
      });
      const skippedCount = files.length - filesToUpload.length;
      if (skippedCount > 0) job.sanityChecks.push(skippedCount + ' unchanged skipped');

      if (!filesToUpload.length){
        job.stage = 'done';
        job.commitSha = baseCommitSha;
        job.message = 'Repo already matches v' + zipVer + ' (0 changed files)';
        job.updatedAt = Date.now();
        saveJob(job);
        renderDeployStatus(job);
        if (typeof showToast === 'function') showToast('Repo already up to date with v' + zipVer);
        return;
      }

      // 4. Upload ONLY changed blobs sequentially (1 at a time + 150ms pacing + 3x retry)
      // Avoids GitHub secondary rate-limit / mobile TLS drops on concurrent POST bursts.
      const treeItems = [];
      for (let i = 0; i < filesToUpload.length; i++){
        const f = filesToUpload[i];
        job.message = 'Uploading ' + (i + 1) + '/' + filesToUpload.length + ': ' + f.path + '…';
        renderDeployStatus(job);
        const bRes = await ghFetchRetry('https://api.github.com/repos/' + cfg.repo + '/git/blobs', {
          method: 'POST',
          headers: Object.assign({}, ghHeaders(cfg.pat), { 'Content-Type': 'application/json' }),
          body: JSON.stringify({ content: uint8ToBase64(f.bytes), encoding: 'base64' })
        }, 'Upload ' + f.path);
        if (!bRes.ok) throw new Error('Blob upload failed for ' + f.path + ' (HTTP ' + bRes.status + ')');
        const bData = await bRes.json();
        treeItems.push({ path: f.path, mode: '100644', type: 'blob', sha: bData.sha });
        if (i + 1 < filesToUpload.length) await sleepMs(150);
      }

      // 5. Create atomic tree (base_tree preserves untouched files, icons & firmware/latest.bin)
      job.message = 'Creating atomic commit on ' + cfg.repo + '@' + cfg.branch + '…';
      renderDeployStatus(job);

      const treeRes = await ghFetchRetry('https://api.github.com/repos/' + cfg.repo + '/git/trees', {
        method: 'POST',
        headers: Object.assign({}, ghHeaders(cfg.pat), { 'Content-Type': 'application/json' }),
        body: JSON.stringify({ base_tree: baseTreeSha, tree: treeItems })
      }, 'Create tree');
      if (!treeRes.ok) throw new Error('Git tree creation failed (HTTP ' + treeRes.status + ')');
      const treeData = await treeRes.json();

      // 6. Create single commit & update branch ref
      const newCommitRes = await ghFetchRetry('https://api.github.com/repos/' + cfg.repo + '/git/commits', {
        method: 'POST',
        headers: Object.assign({}, ghHeaders(cfg.pat), { 'Content-Type': 'application/json' }),
        body: JSON.stringify({
          message: 'Deploy Room Logger v' + zipVer + ' via One-Click Repo Deployer',
          tree: treeData.sha,
          parents: [baseCommitSha]
        })
      }, 'Create commit');
      if (!newCommitRes.ok) throw new Error('Commit creation failed (HTTP ' + newCommitRes.status + ')');
      const newCommitData = await newCommitRes.json();

      const patchRefRes = await ghFetchRetry('https://api.github.com/repos/' + cfg.repo + '/git/refs/heads/' + encodeURIComponent(cfg.branch), {
        method: 'PATCH',
        headers: Object.assign({}, ghHeaders(cfg.pat), { 'Content-Type': 'application/json' }),
        body: JSON.stringify({ sha: newCommitData.sha })
      }, 'Update branch');
      if (!patchRefRes.ok){
        const extra = (patchRefRes.status === 403 || patchRefRes.status === 422) ? ' (ensure PAT has repo + workflow permission if .github/workflows changed)' : '';
        throw new Error('Branch ref update failed (HTTP ' + patchRefRes.status + ')' + extra);
      }

      job.stage = 'done';
      job.commitSha = newCommitData.sha;
      job.message = 'Uploaded ' + filesToUpload.length + ' changed file(s) atomically to ' + cfg.repo + '@' + cfg.branch;
      job.updatedAt = Date.now();
      saveJob(job);
      renderDeployStatus(job);
      if (typeof showToast === 'function') showToast('Repo updated to v' + zipVer + ' in 1 commit!');
      startActionPolling();
    } catch(err){
      job.stage = 'error';
      job.error = err.message;
      job.message = 'Deploy stopped before updating GitHub';
      job.updatedAt = Date.now();
      saveJob(job);
      renderDeployStatus(job);
      if (typeof showToast === 'function') showToast('Deploy failed: ' + err.message);
    } finally {
      if (btn){ btn.disabled = false; btn.textContent = 'Test & Deploy Zip to Repo'; }
    }
  }

  function initDeployerUi(){
    const repoEl = document.getElementById('gh-repo-input');
    const brEl = document.getElementById('gh-branch-input');
    const patEl = document.getElementById('gh-pat-input');
    try {
      if (repoEl) repoEl.value = localStorage.getItem(LS_REPO) || 'metro-pencil/Fetch';
      if (brEl) brEl.value = localStorage.getItem(LS_BRANCH) || 'main';
      if (patEl) patEl.value = localStorage.getItem(LS_PAT) || '';
    } catch(e){}

    const persistGhInputs = () => {
      try {
        if (repoEl && repoEl.value.trim()) localStorage.setItem(LS_REPO, repoEl.value.trim());
        if (brEl && brEl.value.trim()) localStorage.setItem(LS_BRANCH, brEl.value.trim());
        if (patEl) {
          const p = patEl.value.trim();
          if (p) localStorage.setItem(LS_PAT, p);
          else localStorage.removeItem(LS_PAT);
        }
      } catch(e){}
    };
    [repoEl, brEl, patEl].forEach(el => {
      if (!el) return;
      el.addEventListener('input', persistGhInputs);
      el.addEventListener('change', persistGhInputs);
    });

    const job = loadJob();
    renderDeployStatus(job);
    if (job && job.commitSha && job.inoChanged !== false && (!job.actionRun || job.actionRun.head_sha !== job.commitSha || job.actionRun.status !== 'completed')){
      startActionPolling();
    }
    setTimeout(async () => {
      try {
        const host = (typeof getHost === 'function') ? getHost() : '';
        if (!host || typeof appendAuthParam !== 'function') return;
        const res = await fetch(appendAuthParam('https://' + host + '/deployStatus.json'), { cache: 'no-store' });
        if (res.ok){
          const fbJob = await res.json();
          const cur = loadJob();
          if (fbJob && fbJob.repo && (!cur || Number(fbJob.updatedAt || 0) > Number(cur.updatedAt || 0))){
            localStorage.setItem(LS_JOB, JSON.stringify(fbJob));
            renderDeployStatus(fbJob);
            if (fbJob.commitSha && fbJob.inoChanged !== false && (!fbJob.actionRun || fbJob.actionRun.head_sha !== fbJob.commitSha || fbJob.actionRun.status !== 'completed')){
              startActionPolling();
            }
          }
        }
      } catch(e){}
    }, 2400);
  }

  window.runOneClickRepoDeploy = runOneClickRepoDeploy;
  window.pollDeployActions = pollDeployActions;
  setTimeout(initDeployerUi, 400);
})();
