// Room Logger — One-Click Repo Zip Deployer & GitHub Actions Monitor (v3.23.0)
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
    // Also mirror non-secret status to Firebase /deployStatus.json so status survives across reloads/devices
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

  async function sha256Hex(uint8){
    const buf = await crypto.subtle.digest('SHA-256', uint8);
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
      box.innerHTML = '<div class="ota-meta" style="margin:0;">Select a Room Logger <code>.zip</code> file to unzip, sanity-test, and replace your GitHub repo in one atomic commit.</div>';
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

    let actionHtml = '<span class="minimal-pill-hint">Waiting for status…</span>';
    if (job.actionRun && job.actionRun.head_sha === job.commitSha){
      const r = job.actionRun;
      const cls = r.conclusion === 'success' ? 'ok' : ((r.conclusion === 'failure' || r.conclusion === 'cancelled' || r.conclusion === 'timed_out') ? 'err' : 'warn');
      const stTxt = r.conclusion ? (r.status + ' · ' + r.conclusion.toUpperCase()) : String(r.status || 'queued').toUpperCase();
      actionHtml = '<span class="status-pill ' + cls + '">' + escapeHtml(stTxt) + '</span> ' +
        (r.name ? ('<b>' + escapeHtml(r.name) + '</b> ') : '') +
        (r.html_url ? ('<a href="' + escapeHtml(r.html_url) + '" target="_blank" rel="noopener" style="color:var(--accent);text-decoration:underline;">Open Action</a>') : '') +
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
    box.innerHTML =
      '<div class="hw-ev-row">' +
        '<div class="hw-ev-head"><span class="hw-ev-dev">' + escapeHtml(job.version ? ('v' + job.version) : (job.fileName || 'Deploy')) + '</span>' +
        inoBadge +
        '<span class="hw-ev-time">' + escapeHtml(whenStr) + '</span></div>' +
        '<div class="hw-ev-cause">' + escapeHtml(job.message || '') + (job.commitSha ? (' · Commit <code>' + escapeHtml(job.commitSha.slice(0, 7)) + '</code>') : '') + '</div>' +
        checksHtml + errHtml +
        '<div style="margin-top:8px;font-size:12px;"><b>Actions Tab:</b> ' + actionHtml + '</div>' +
      '</div>';
  }

  async function pollDeployActions(manual){
    const job = loadJob();
    if (!job || !job.repo || !job.commitSha){
      if (manual && typeof showToast === 'function') showToast('No recent deploy commit to check');
      return;
    }
    const cfg = getGhConfig();
    try {
      const res = await fetch('https://api.github.com/repos/' + job.repo + '/actions/runs?per_page=10&_=' + Date.now(), {
        headers: ghHeaders(cfg.pat), cache: 'no-store'
      });
      if (!res.ok) throw new Error('Actions API HTTP ' + res.status);
      const data = await res.json();
      const runs = Array.isArray(data.workflow_runs) ? data.workflow_runs : [];
      // Strictly match the deployed commitSha — never fall back to an older unrelated run!
      const match = runs.find(r => r.head_sha === job.commitSha) || null;
      if (match){
        let errorDetail = '';
        if (match.conclusion && match.conclusion !== 'success' && cfg.pat){
          try {
            const jr = await fetch(match.jobs_url, { headers: ghHeaders(cfg.pat), cache: 'no-store' });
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
          id: match.id,
          name: match.name,
          status: match.status,
          conclusion: match.conclusion,
          html_url: match.html_url,
          head_sha: match.head_sha,
          errorDetail
        };
        job.updatedAt = Date.now();
        saveJob(job);
        renderDeployStatus(job);
        if (match.status === 'completed' && pollTimer){
          clearInterval(pollTimer);
          pollTimer = null;
        }
      } else if (job.inoChanged === false){
        // Firmware did not change and no workflow run exists for this commit — stop polling cleanly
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
      if (!j || ticks > 60 || (j.actionRun && j.actionRun.head_sha === j.commitSha && j.actionRun.status === 'completed')){
        clearInterval(pollTimer); pollTimer = null; return;
      }
      if (j.inoChanged === false && ticks >= 2){
        clearInterval(pollTimer); pollTimer = null; return;
      }
      pollDeployActions(false);
    }, 6000);
  }

  async function fetchRemoteFileSha256(repo, branch, pat, path){
    try {
      const res = await fetch('https://api.github.com/repos/' + repo + '/contents/' + path.split('/').map(encodeURIComponent).join('/') + '?ref=' + encodeURIComponent(branch), {
        headers: Object.assign({}, ghHeaders(pat), { Accept: 'application/vnd.github.raw+json' }),
        cache: 'no-store'
      });
      if (!res.ok) return null;
      const buf = new Uint8Array(await res.arrayBuffer());
      return await sha256Hex(buf);
    } catch(e){ return null; }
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

      // Strip common top-level wrapper folder if every file shares one (excluding room_logger/ or .github/)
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
        files.push({ path: cleanPath, bytes, text });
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

      // JS syntax verification on every .js file
      let jsCount = 0;
      for (const f of files){
        if (f.path.endsWith('.js')){
          try { new Function(f.text); }
          catch(e){ throw new Error('JS syntax error in ' + f.path + ': ' + e.message); }
          jsCount++;
        }
      }
      job.sanityChecks.push(jsCount + ' JS files syntax OK');

      // Firmware check & SHA-256 comparison
      let newInoSha = null;
      if (byPath['room_logger/room_logger.ino']){
        const inoTxt = byPath['room_logger/room_logger.ino'].text;
        const braceDiff = checkCppBraces(inoTxt);
        if (braceDiff !== 0) throw new Error('room_logger.ino brace mismatch (depth=' + braceDiff + ')');
        if (inoTxt.includes('esp_task_wdt_reset') && !inoTxt.includes('esp_task_wdt.h')){
          throw new Error('room_logger.ino calls esp_task_wdt_reset without #include <esp_task_wdt.h>');
        }
        newInoSha = await sha256Hex(byPath['room_logger/room_logger.ino'].bytes);
        job.sanityChecks.push('room_logger.ino braces OK');
      }

      // 3. Fetch current repo HEAD & compare room_logger.ino + workflow file
      job.message = 'Connecting to GitHub (' + cfg.repo + '@' + cfg.branch + ')…';
      renderDeployStatus(job);

      const refRes = await fetch('https://api.github.com/repos/' + cfg.repo + '/git/ref/heads/' + encodeURIComponent(cfg.branch), {
        headers: ghHeaders(cfg.pat), cache: 'no-store'
      });
      if (!refRes.ok) throw new Error('GitHub branch lookup failed (HTTP ' + refRes.status + ')');
      const refData = await refRes.json();
      const baseCommitSha = refData.object.sha;

      const commitRes = await fetch('https://api.github.com/repos/' + cfg.repo + '/git/commits/' + baseCommitSha, {
        headers: ghHeaders(cfg.pat), cache: 'no-store'
      });
      if (!commitRes.ok) throw new Error('GitHub base commit lookup failed (HTTP ' + commitRes.status + ')');
      const commitData = await commitRes.json();
      const baseTreeSha = commitData.tree.sha;

      // Compare live room_logger/room_logger.ino in repo against zip
      if (newInoSha){
        const oldSha = await fetchRemoteFileSha256(cfg.repo, cfg.branch, cfg.pat, 'room_logger/room_logger.ino');
        job.inoChanged = oldSha ? (oldSha !== newInoSha) : true;
      }

      // Skip re-uploading unchanged .github/workflows/* files so PATs without 'workflow' scope still succeed!
      const filesToUpload = [];
      for (const f of files){
        if (f.path.startsWith('.github/workflows/')){
          const localWfSha = await sha256Hex(f.bytes);
          const remoteWfSha = await fetchRemoteFileSha256(cfg.repo, cfg.branch, cfg.pat, f.path);
          if (remoteWfSha && remoteWfSha === localWfSha){
            job.sanityChecks.push('Workflow unchanged (skipped)');
            continue;
          }
        }
        filesToUpload.push(f);
      }

      // 4. Create blobs in parallel batches of 6
      job.message = 'Uploading ' + filesToUpload.length + ' files to GitHub…';
      renderDeployStatus(job);

      const treeItems = [];
      for (let i = 0; i < filesToUpload.length; i += 6){
        const batch = filesToUpload.slice(i, i + 6);
        const created = await Promise.all(batch.map(async f => {
          const bRes = await fetch('https://api.github.com/repos/' + cfg.repo + '/git/blobs', {
            method: 'POST',
            headers: Object.assign({}, ghHeaders(cfg.pat), { 'Content-Type': 'application/json' }),
            body: JSON.stringify({ content: uint8ToBase64(f.bytes), encoding: 'base64' })
          });
          if (!bRes.ok) throw new Error('Blob upload failed for ' + f.path + ' (HTTP ' + bRes.status + ')');
          const bData = await bRes.json();
          return { path: f.path, mode: '100644', type: 'blob', sha: bData.sha };
        }));
        treeItems.push(...created);
      }

      // 5. Create atomic tree (base_tree preserves icons & firmware/latest.bin outside the zip while replacing every file in zip)
      const treeRes = await fetch('https://api.github.com/repos/' + cfg.repo + '/git/trees', {
        method: 'POST',
        headers: Object.assign({}, ghHeaders(cfg.pat), { 'Content-Type': 'application/json' }),
        body: JSON.stringify({ base_tree: baseTreeSha, tree: treeItems })
      });
      if (!treeRes.ok) throw new Error('Git tree creation failed (HTTP ' + treeRes.status + ')');
      const treeData = await treeRes.json();

      // 6. Create single commit & update branch ref
      const newCommitRes = await fetch('https://api.github.com/repos/' + cfg.repo + '/git/commits', {
        method: 'POST',
        headers: Object.assign({}, ghHeaders(cfg.pat), { 'Content-Type': 'application/json' }),
        body: JSON.stringify({
          message: 'Deploy Room Logger v' + zipVer + ' via One-Click Repo Deployer',
          tree: treeData.sha,
          parents: [baseCommitSha]
        })
      });
      if (!newCommitRes.ok) throw new Error('Commit creation failed (HTTP ' + newCommitRes.status + ')');
      const newCommitData = await newCommitRes.json();

      const patchRefRes = await fetch('https://api.github.com/repos/' + cfg.repo + '/git/refs/heads/' + encodeURIComponent(cfg.branch), {
        method: 'PATCH',
        headers: Object.assign({}, ghHeaders(cfg.pat), { 'Content-Type': 'application/json' }),
        body: JSON.stringify({ sha: newCommitData.sha })
      });
      if (!patchRefRes.ok){
        const extra = (patchRefRes.status === 403 || patchRefRes.status === 422) ? ' (ensure PAT has repo + workflow permission if .github/workflows changed)' : '';
        throw new Error('Branch ref update failed (HTTP ' + patchRefRes.status + ')' + extra);
      }

      job.stage = 'done';
      job.commitSha = newCommitData.sha;
      job.message = 'Uploaded ' + filesToUpload.length + ' files atomically to ' + cfg.repo + '@' + cfg.branch;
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

    const job = loadJob();
    renderDeployStatus(job);
    if (job && job.commitSha && job.inoChanged !== false && (!job.actionRun || job.actionRun.head_sha !== job.commitSha || job.actionRun.status !== 'completed')){
      startActionPolling();
    }
    // Always check Firebase /deployStatus.json to sync newer status across reloads or devices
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
