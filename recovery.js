// Room Logger — Hardware Faults Timeline & Un-Indexed Data Time-Placement Engine (v3.18.0)
// Runs multi-signal mathematical placement (boundary continuity + slope matching +
// 24h empirical diurnal T/H/slope cross-correlation), supports ESP32 offload & Gemini AI second opinion.

window.hwEventsList = [];

(function(){
  const HW_EVENTS_LS = 'rl_hw_events_cache_v1';
  const UNINDEXED_LS = 'rl_unindexed_cache_v1';
  let unindexedSessions = {};
  let unindexedPredictions = {};
  let espUnindexedTemplate = null;

  try {
    const cachedEv = JSON.parse(localStorage.getItem(HW_EVENTS_LS) || '[]');
    if (Array.isArray(cachedEv)) window.hwEventsList = cachedEv;
  } catch(e) {}

  async function fetchJsonFast(url, timeoutMs){
    const ctrl = (typeof AbortController !== 'undefined') ? new AbortController() : null;
    const timer = ctrl ? setTimeout(() => ctrl.abort(), timeoutMs || 4500) : null;
    try {
      const res = await fetch(url, { cache: 'no-store', signal: ctrl ? ctrl.signal : undefined });
      if (!res.ok) return null;
      return await res.json();
    } catch(e) { return null; }
    finally { if (timer) clearTimeout(timer); }
  }

  // ---------- 1. Hardware Faults Timeline (DHT22 & RTC start/stop events) ----------
  async function fetchHwEvents(){
    const host = (typeof getHost === 'function') ? getHost() : '';
    if (!host) return window.hwEventsList;
    const data = await fetchJsonFast(appendAuthParam('https://' + host + '/hwEvents.json'), 4000);
    if (Array.isArray(data)){
      window.hwEventsList = data.filter(Boolean).sort((a, b) => (Number(b.epoch || 0) - Number(a.epoch || 0)));
      try { localStorage.setItem(HW_EVENTS_LS, JSON.stringify(window.hwEventsList)); } catch(e) {}
      renderHwEventsCard();
      if (typeof tempChart !== 'undefined' && tempChart) tempChart.update('none');
      if (typeof humChart !== 'undefined' && humChart) humChart.update('none');
    }
    return window.hwEventsList;
  }

  function renderHwEventsCard(){
    const listEl = document.getElementById('hw-events-list');
    const pillEl = document.getElementById('hw-events-pill');
    const evs = window.hwEventsList || [];
    if (pillEl){
      const faults = evs.filter(e => e.state === 'down').length;
      pillEl.textContent = faults > 0 ? (faults + ' fault' + (faults === 1 ? '' : 's')) : (evs.length ? 'All healthy' : 'No faults');
    }
    if (!listEl) return;
    if (!evs.length){
      listEl.innerHTML = '<div class="ota-meta" style="margin:0;">No DHT22 or RTC failure events recorded yet. Once Firmware Build 15+ runs, every sensor/clock drop and recovery is logged here and marked on the graphs.</div>';
      return;
    }
    listEl.innerHTML = evs.slice(0, 25).map(e => {
      const dev = String(e.device || 'hw').toUpperCase();
      const isDown = e.state === 'down';
      const badgeCls = isDown ? 'err' : (dev === 'BOOT' ? 'warn' : 'ok');
      const stateTxt = isDown ? 'FAILED' : (dev === 'BOOT' ? 'BOOT' : 'RECOVERED');
      const when = (e.epoch && Number(e.epoch) > 1600000000)
        ? new Date(Number(e.epoch) * 1000).toLocaleString()
        : ('Uptime ' + Number(e.uptimeSec || 0) + 's (no clock)');
      const downStr = (!isDown && Number(e.downtimeSec || 0) > 0) ? (' · down ' + Number(e.downtimeSec) + 's') : '';
      return '<div class="hw-ev-row">' +
        '<div class="hw-ev-head"><span class="hw-ev-dev">' + escapeHtml(dev) + '</span>' +
        '<span class="status-pill ' + badgeCls + '">' + stateTxt + '</span>' +
        '<span class="hw-ev-time">' + escapeHtml(when + downStr) + '</span></div>' +
        '<div class="hw-ev-cause">' + escapeHtml(e.cause || '—') + '</div></div>';
    }).join('');
  }

  // ---------- 2. Mathematical Time-Placement Engine for Un-Indexed Readings ----------
  function buildDiurnalTemplate(validReadings){
    // Build 24 hourly bins of (meanT, stdT, meanH, stdH, slopeT_per_hr, slopeH_per_hr)
    const bins = Array.from({ length: 24 }, () => ({ t: [], h: [] }));
    const cutoff = Date.now() - 14 * 86400 * 1000;
    for (const r of (validReadings || [])){
      if (!r || !r.epochMs || r.epochMs < cutoff) continue;
      const tv = r.temp !== undefined ? r.temp : r.t;
      const hv = r.hum !== undefined ? r.hum : r.h;
      if (!Number.isFinite(tv) || !Number.isFinite(hv)) continue;
      const hr = new Date(r.epochMs).getHours();
      bins[hr].t.push(tv);
      bins[hr].h.push(hv);
    }
    const tpl = bins.map((b, hr) => {
      if (!b.t.length) return null;
      const mT = b.t.reduce((a, v) => a + v, 0) / b.t.length;
      const mH = b.h.reduce((a, v) => a + v, 0) / b.h.length;
      const sT = Math.max(0.5, Math.sqrt(b.t.reduce((a, v) => a + (v - mT) ** 2, 0) / b.t.length));
      const sH = Math.max(2.0, Math.sqrt(b.h.reduce((a, v) => a + (v - mH) ** 2, 0) / b.h.length));
      return { hr, mT, sT, mH, sH, slopeT: 0, slopeH: 0 };
    });
    // Merge ESP32 24h template if any hour bin is empty
    if (espUnindexedTemplate && Array.isArray(espUnindexedTemplate.hourlyTemplate24h)){
      for (const p of espUnindexedTemplate.hourlyTemplate24h){
        if (p && tpl[p.hr] === null){
          tpl[p.hr] = { hr: p.hr, mT: p.t, sT: 1.5, mH: p.h, sH: 5.0, slopeT: 0, slopeH: 0 };
        }
      }
    }
    // Compute circular hourly slopes (dT/dh, dH/dh)
    for (let hr = 0; hr < 24; hr++){
      if (!tpl[hr]) continue;
      const prev = tpl[(hr + 23) % 24] || tpl[hr];
      const next = tpl[(hr + 1) % 24] || tpl[hr];
      tpl[hr].slopeT = (next.mT - prev.mT) / 2;
      tpl[hr].slopeH = (next.mH - prev.mH) / 2;
    }
    return tpl;
  }

  function interpDiurnal(tpl, epochSec){
    const d = new Date(epochSec * 1000);
    const h = d.getHours() + d.getMinutes() / 60;
    const h0 = Math.floor(h) % 24;
    const h1 = (h0 + 1) % 24;
    const frac = h - Math.floor(h);
    const a = tpl[h0] || tpl[h1];
    const b = tpl[h1] || tpl[h0];
    if (!a || !b) return null;
    return {
      mT: a.mT + (b.mT - a.mT) * frac,
      sT: a.sT + (b.sT - a.sT) * frac,
      mH: a.mH + (b.mH - a.mH) * frac,
      sH: a.sH + (b.sH - a.sH) * frac,
      slopeT: a.slopeT + (b.slopeT - a.slopeT) * frac,
      slopeH: a.slopeH + (b.slopeH - a.slopeH) * frac
    };
  }

  function linearSlope(pts, key){
    if (!pts || pts.length < 2) return 0;
    const t0 = pts[0].x;
    let sx = 0, sy = 0, sxx = 0, sxy = 0, n = pts.length;
    for (const p of pts){
      const x = (p.x - t0) / 3600; // hours
      const y = p[key];
      sx += x; sy += y; sxx += x * x; sxy += x * y;
    }
    const denom = n * sxx - sx * sx;
    return Math.abs(denom) > 1e-6 ? ((n * sxy - sx * sy) / denom) : 0;
  }

  function pearson(a, b){
    if (a.length < 3 || a.length !== b.length) return 0;
    const ma = a.reduce((s, v) => s + v, 0) / a.length;
    const mb = b.reduce((s, v) => s + v, 0) / b.length;
    let num = 0, da = 0, db = 0;
    for (let i = 0; i < a.length; i++){
      const xa = a[i] - ma, xb = b[i] - mb;
      num += xa * xb; da += xa * xa; db += xb * xb;
    }
    return (da > 1e-6 && db > 1e-6) ? (num / Math.sqrt(da * db)) : 0;
  }

  function solveUnindexedSession(session, validReadings){
    const pts = (session && Array.isArray(session.points)) ? session.points.filter(p => Number.isFinite(p.t) && Number.isFinite(p.h)) : [];
    if (!pts.length) return [];
    const sortedPts = pts.slice().sort((a, b) => a.relSec - b.relSec);
    const firstRel = sortedPts[0].relSec;
    const lastRel = sortedPts[sortedPts.length - 1].relSec;
    const spanSec = Math.max(60, lastRel - firstRel);

    const indexed = (validReadings || []).map(r => ({
      ep: Math.round(r.epochMs / 1000),
      t: r.temp !== undefined ? r.temp : r.t,
      h: r.hum !== undefined ? r.hum : r.h
    })).filter(r => r.ep > 1600000000 && Number.isFinite(r.t) && Number.isFinite(r.h))
      .sort((a, b) => a.ep - b.ep);

    const upperEnd = Number(session.uploadEpoch || Math.floor(Date.now() / 1000));
    const lowerStart = (session.lastKnownEpoch && Number(session.lastKnownEpoch) > 1600000000)
      ? Number(session.lastKnownEpoch)
      : (upperEnd - 7 * 86400);

    // Find all feasible non-overlapping gaps inside [lowerStart, upperEnd]
    const inWin = indexed.filter(r => r.ep >= lowerStart - 3600 && r.ep <= upperEnd + 3600);
    const gaps = [];
    if (!inWin.length){
      gaps.push({ gStart: lowerStart, gEnd: upperEnd, before: null, after: null });
    } else {
      if (inWin[0].ep - lowerStart >= spanSec + 60){
        gaps.push({ gStart: lowerStart, gEnd: inWin[0].ep, before: null, after: inWin[0] });
      }
      for (let i = 0; i < inWin.length - 1; i++){
        const dt = inWin[i + 1].ep - inWin[i].ep;
        if (dt >= spanSec + 60){
          gaps.push({ gStart: inWin[i].ep, gEnd: inWin[i + 1].ep, before: inWin[i], after: inWin[i + 1] });
        }
      }
      const tail = inWin[inWin.length - 1];
      if (upperEnd - tail.ep >= spanSec + 60){
        gaps.push({ gStart: tail.ep, gEnd: upperEnd, before: tail, after: null });
      }
    }
    if (!gaps.length){
      gaps.push({ gStart: Math.max(lowerStart, upperEnd - spanSec - 3600), gEnd: upperEnd, before: inWin[inWin.length - 1] || null, after: null });
    }

    const tpl = buildDiurnalTemplate(validReadings);
    // Downsample unindexed points to at most 40 evenly spaced points for fast scoring
    const stride = Math.max(1, Math.floor(sortedPts.length / 72));
    const samplePts = sortedPts.filter((_, i) => i % stride === 0 || i === sortedPts.length - 1);
    const headPts = samplePts.slice(0, Math.min(5, samplePts.length)).map(p => ({ x: p.relSec, t: p.t, h: p.h }));
    const tailPts = samplePts.slice(-Math.min(5, samplePts.length)).map(p => ({ x: p.relSec, t: p.t, h: p.h }));
    const headSlopeT = linearSlope(headPts, 't');
    const tailSlopeT = linearSlope(tailPts, 't');

    const candidates = [];
    for (const g of gaps){
      const minT0 = g.gStart + 30;
      const maxT0 = Math.max(minT0, g.gEnd - spanSec - 30);
      const stepSec = Math.max(300, Math.floor((maxT0 - minT0) / 160)); // 5-min resolution up to 160 probes per gap

      // Compute boundary slopes from indexed readings adjacent to this gap
      let beforeSlopeT = null, afterSlopeT = null;
      if (g.before){
        const bSlice = indexed.filter(r => r.ep <= g.before.ep && r.ep >= g.before.ep - 3600).slice(-6).map(r => ({ x: r.ep, t: r.t, h: r.h }));
        if (bSlice.length >= 2) beforeSlopeT = linearSlope(bSlice, 't');
      }
      if (g.after){
        const aSlice = indexed.filter(r => r.ep >= g.after.ep && r.ep <= g.after.ep + 3600).slice(0, 6).map(r => ({ x: r.ep, t: r.t, h: r.h }));
        if (aSlice.length >= 2) afterSlopeT = linearSlope(aSlice, 't');
      }

      const testStarts = new Set([minT0, maxT0]);
      for (let t0 = minT0; t0 <= maxT0; t0 += stepSec) testStarts.add(t0);

      for (const t0 of testStarts){
        const tEnd = t0 + spanSec;

        // 1. Boundary continuity score (0..1)
        let bSum = 0, bCnt = 0;
        if (g.before){
          const dtH = Math.max(0.15, (t0 - g.before.ep) / 3600);
          const dT = Math.abs(sortedPts[0].t - g.before.t) / Math.sqrt(dtH);
          const dH = Math.abs(sortedPts[0].h - g.before.h) / Math.sqrt(dtH);
          bSum += Math.exp(-0.5 * ((dT / 1.8) ** 2 + (dH / 7.5) ** 2));
          bCnt++;
        }
        if (g.after){
          const dtH = Math.max(0.15, (g.after.ep - tEnd) / 3600);
          const dT = Math.abs(sortedPts[sortedPts.length - 1].t - g.after.t) / Math.sqrt(dtH);
          const dH = Math.abs(sortedPts[sortedPts.length - 1].h - g.after.h) / Math.sqrt(dtH);
          bSum += Math.exp(-0.5 * ((dT / 1.8) ** 2 + (dH / 7.5) ** 2));
          bCnt++;
        }
        const boundaryScore = bCnt > 0 ? (bSum / bCnt) : 0.55;

        // 2. Slope match score (boundary slopes + diurnal expected slope) (0..1)
        let slSum = 0, slCnt = 0;
        if (beforeSlopeT !== null){
          slSum += Math.exp(-Math.abs(headSlopeT - beforeSlopeT) / 1.5);
          slCnt++;
        }
        if (afterSlopeT !== null){
          slSum += Math.exp(-Math.abs(tailSlopeT - afterSlopeT) / 1.5);
          slCnt++;
        }
        const midTpl = interpDiurnal(tpl, (t0 + tEnd) / 2);
        if (midTpl){
          const segSlopeT = linearSlope(samplePts.map(p => ({ x: p.relSec, t: p.t, h: p.h })), 't');
          slSum += Math.exp(-Math.abs(segSlopeT - midTpl.slopeT) / 1.2);
          slCnt++;
        }
        const slopeScore = slCnt > 0 ? (slSum / slCnt) : 0.5;

        // 3. Diurnal T/H cross-correlation + RMSE score (0..1)
        const obsT = [], expT = [], obsH = [], expH = [];
        let zErrSum = 0, zErrN = 0;
        for (const p of samplePts){
          const ep = t0 + (p.relSec - firstRel);
          const d = interpDiurnal(tpl, ep);
          if (!d) continue;
          obsT.push(p.t); expT.push(d.mT);
          obsH.push(p.h); expH.push(d.mH);
          zErrSum += Math.abs(p.t - d.mT) / d.sT + Math.abs(p.h - d.mH) / d.sH;
          zErrN += 2;
        }
        let diurnalScore = 0.5;
        if (zErrN > 0){
          const rmsePart = Math.exp(-0.35 * (zErrSum / zErrN));
          const corrPart = obsT.length >= 4 ? (0.5 + 0.25 * pearson(obsT, expT) + 0.25 * pearson(obsH, expH)) : 0.5;
          diurnalScore = 0.65 * rmsePart + 0.35 * corrPart;
        }

        // 4. Gap-fit ratio (0..1)
        const gapDur = Math.max(spanSec, g.gEnd - g.gStart);
        const fitScore = Math.min(1, spanSec / gapDur);

        const total = 0.35 * boundaryScore + 0.25 * slopeScore + 0.30 * diurnalScore + 0.10 * fitScore;
        candidates.push({
          startEpoch: Math.round(t0),
          endEpoch: Math.round(tEnd),
          firstRel,
          confidencePct: Math.round(Math.max(5, Math.min(99, total * 100))),
          boundaryPct: Math.round(boundaryScore * 100),
          slopePct: Math.round(slopeScore * 100),
          diurnalPct: Math.round(diurnalScore * 100),
          gapStart: g.gStart,
          gapEnd: g.gEnd,
          beforePt: g.before,
          afterPt: g.after
        });
      }
    }

    // If ESP32 stayed powered in the same boot until NTP synced, exactBootEpoch gives the exact second-accurate timestamp!
    const top = [];
    if (session.exactBootEpoch && Number(session.exactBootEpoch) > 1600000000){
      const exactStart = Math.round(Number(session.exactBootEpoch) + firstRel);
      top.push({
        startEpoch: exactStart,
        endEpoch: Math.round(exactStart + spanSec),
        firstRel,
        confidencePct: 100,
        boundaryPct: 100,
        slopePct: 100,
        diurnalPct: 100,
        exactSameBoot: true
      });
    }
    // Deduplicate local maxima separated by >= 30 min and return Top 3
    candidates.sort((a, b) => b.confidencePct - a.confidencePct);
    for (const c of candidates){
      if (top.every(t => Math.abs(t.startEpoch - c.startEpoch) >= 1800)){
        top.push(c);
        if (top.length >= 3) break;
      }
    }
    return top;
  }

  function renderMiniCurveSvg(points){
    if (!points || points.length < 2) return '';
    const W = 220, H = 48, pad = 4;
    const ts = points.map(p => p.t);
    const minT = Math.min(...ts), maxT = Math.max(...ts);
    const spanT = Math.max(0.5, maxT - minT);
    const r0 = points[0].relSec, r1 = points[points.length - 1].relSec;
    const spanR = Math.max(1, r1 - r0);
    const d = points.map((p, i) => {
      const x = pad + ((p.relSec - r0) / spanR) * (W - 2 * pad);
      const y = H - pad - ((p.t - minT) / spanT) * (H - 2 * pad);
      return (i === 0 ? 'M' : 'L') + x.toFixed(1) + ',' + y.toFixed(1);
    }).join(' ');
    return '<svg viewBox="0 0 ' + W + ' ' + H + '" class="unidx-svg" aria-hidden="true">' +
      '<path d="' + d + '" fill="none" stroke="var(--temp)" stroke-width="2" stroke-linecap="round"/></svg>';
  }

  async function fetchUnindexedSessions(){
    const host = (typeof getHost === 'function') ? getHost() : '';
    if (!host) return;
    const [raw, pred] = await Promise.all([
      fetchJsonFast(appendAuthParam('https://' + host + '/unindexed.json'), 4500),
      fetchJsonFast(appendAuthParam('https://' + host + '/unindexedPredictions.json'), 4000)
    ]);
    const merged = {};
    if (raw && typeof raw === 'object'){
      for (const [nodeKey, val] of Object.entries(raw)){
        if (!val || !Array.isArray(val.points) || !val.points.length) continue;
        const bid = String(val.bootId || nodeKey);
        if (!merged[bid]){
          merged[bid] = {
            bootId: bid,
            nodeKeys: [nodeKey],
            lastKnownEpoch: Number(val.lastKnownEpoch || 0),
            uploadEpoch: Number(val.uploadEpoch || 0),
            exactBootEpoch: Number(val.exactBootEpoch || 0),
            points: val.points.slice()
          };
        } else {
          merged[bid].nodeKeys.push(nodeKey);
          if (Number(val.lastKnownEpoch || 0) > merged[bid].lastKnownEpoch) merged[bid].lastKnownEpoch = Number(val.lastKnownEpoch);
          if (Number(val.uploadEpoch || 0) > merged[bid].uploadEpoch) merged[bid].uploadEpoch = Number(val.uploadEpoch);
          if (Number(val.exactBootEpoch || 0) > 1600000000) merged[bid].exactBootEpoch = Number(val.exactBootEpoch);
          merged[bid].points.push(...val.points);
        }
      }
      // Sort and deduplicate merged points by relSec so multi-chunk curves & spans are always in chronological order
      for (const bid of Object.keys(merged)){
        const seen = new Set();
        merged[bid].points = merged[bid].points
          .filter(p => p && Number.isFinite(p.relSec) && Number.isFinite(p.t) && Number.isFinite(p.h))
          .sort((a, b) => a.relSec - b.relSec)
          .filter(p => { if (seen.has(p.relSec)) return false; seen.add(p.relSec); return true; });
      }
    }
    unindexedSessions = merged;
    if (pred && typeof pred === 'object') espUnindexedTemplate = pred;
    try { localStorage.setItem(UNINDEXED_LS, JSON.stringify(unindexedSessions)); } catch(e) {}
    renderUnindexedRecoveryCard();
  }

  function renderUnindexedRecoveryCard(){
    const listEl = document.getElementById('unindexed-list');
    const pillEl = document.getElementById('unindexed-pill');
    const keys = Object.keys(unindexedSessions || {}).filter(k => unindexedSessions[k] && Array.isArray(unindexedSessions[k].points) && unindexedSessions[k].points.length);
    if (pillEl) pillEl.textContent = keys.length ? (keys.length + ' pending') : '0 pending';
    if (!listEl) return;

    if (!keys.length){
      listEl.innerHTML = '<div class="ota-meta" style="margin:0;">No un-indexed sessions waiting in Firebase. If both RTC and Wi-Fi/NTP ever drop during a boot, ESP32 Build 15+ saves those readings safely and uploads them here for mathematical &amp; AI time-placement.</div>';
      return;
    }

    const validReadings = (typeof getValidSorted === 'function') ? getValidSorted() : [];
    const baselineSig = validReadings.length + '_' + (validReadings.length ? validReadings[validReadings.length - 1].epochMs : 0);
    if (window._unidxBaselineSig !== baselineSig){
      unindexedPredictions = {};
      window._unidxBaselineSig = baselineSig;
    }
    listEl.innerHTML = keys.map(bootId => {
      const s = unindexedSessions[bootId];
      const pts = s.points || [];
      const spanMin = pts.length >= 2 ? Math.max(1, Math.round((pts[pts.length - 1].relSec - pts[0].relSec) / 60)) : 1;
      const spanLabel = spanMin >= 60 ? (Math.floor(spanMin / 60) + 'h ' + (spanMin % 60) + 'm') : (spanMin + ' min');
      const preds = unindexedPredictions[bootId] || solveUnindexedSession(s, validReadings);
      unindexedPredictions[bootId] = preds;

      const candHtml = preds.map((c, idx) => {
        const startStr = new Date(c.startEpoch * 1000).toLocaleString();
        const endStr = new Date(c.endEpoch * 1000).toLocaleTimeString();
        return '<div class="unidx-cand">' +
          '<div><b>#' + (idx + 1) + ' · ' + c.confidencePct + '% match</b> · ' + escapeHtml(startStr + ' → ' + endStr) +
          '<div class="ota-meta" style="margin:2px 0 0;">Boundary ' + c.boundaryPct + '% · Slope ' + c.slopePct + '% · Diurnal ' + c.diurnalPct + '%</div></div>' +
          '<button type="button" class="btn-primary" style="min-height:30px;padding:4px 10px;font-size:11px;" onclick="approveUnindexedPlacement(\'' + escapeHtml(bootId) + '\',' + c.startEpoch + ')">Approve &amp; Place</button>' +
          '</div>';
      }).join('');

      const defaultIso = preds[0] ? new Date(preds[0].startEpoch * 1000 - new Date().getTimezoneOffset() * 60000).toISOString().slice(0, 16) : '';
      return '<div class="unidx-card">' +
        '<div class="hw-ev-head"><span class="hw-ev-dev">Session ' + escapeHtml(bootId) + '</span>' +
        '<span class="status-pill warn">' + pts.length + ' pts · ' + spanMin + ' min</span></div>' +
        renderMiniCurveSvg(pts) +
        '<div class="unidx-cands">' + candHtml + '</div>' +
        '<div class="unidx-actions">' +
          '<input type="datetime-local" id="custom-ts-' + escapeHtml(bootId) + '" value="' + defaultIso + '" style="flex:1;min-width:160px;">' +
          '<button type="button" class="btn-ghost" onclick="approveCustomUnindexed(\'' + escapeHtml(bootId) + '\')">Place Custom Time</button>' +
          '<button type="button" class="btn-ghost" onclick="askGeminiForUnindexed(\'' + escapeHtml(bootId) + '\')">Ask Gemini AI</button>' +
          '<button type="button" class="btn-ghost" onclick="discardUnindexedSession(\'' + escapeHtml(bootId) + '\')">Discard</button>' +
        '</div>' +
        '<div class="ota-meta" id="unidx-ai-' + escapeHtml(bootId) + '" style="margin-top:6px;"></div>' +
      '</div>';
    }).join('');
  }

  async function approveUnindexedPlacement(bootId, startEpochSec){
    const s = unindexedSessions[bootId];
    const host = (typeof getHost === 'function') ? getHost() : '';
    if (!s || !host || !startEpochSec) return;
    const pts = (s.points || []).slice().sort((a, b) => a.relSec - b.relSec);
    if (!pts.length) return;
    const firstRel = pts[0].relSec;
    try {
      for (let i = 0; i < pts.length; i += 250){
        const chunk = pts.slice(i, i + 250);
        const patchBody = {};
        for (const p of chunk){
          const ep = Math.round(Number(startEpochSec) + (p.relSec - firstRel));
          patchBody[String(ep)] = { temp: p.t, hum: p.h, t: ep, recoveredFrom: bootId };
        }
        const res = await fetch('https://' + host + '/readings.json' + getFbAuthParam(), {
          method: 'PATCH',
          headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify(patchBody)
        });
        if (!res.ok) throw new Error('Firebase PATCH HTTP ' + res.status);
      }
      const delKeys = Array.isArray(s.nodeKeys) && s.nodeKeys.length ? s.nodeKeys : [bootId];
      await Promise.all(delKeys.map(nk =>
        fetch('https://' + host + '/unindexed/' + encodeURIComponent(nk) + '.json' + getFbAuthParam(), { method: 'DELETE' }).catch(() => {})
      ));
      delete unindexedSessions[bootId];
      renderUnindexedRecoveryCard();
      showToast('Placed ' + pts.length + ' recovered readings into Firebase!');
      if (typeof fetchReadings === 'function') fetchReadings();
    } catch(err) {
      showToast('Placement failed: ' + err.message);
    }
  }

  function approveCustomUnindexed(bootId){
    const inp = document.getElementById('custom-ts-' + bootId);
    if (!inp || !inp.value){ showToast('Pick a start date/time first'); return; }
    const ep = Math.floor(new Date(inp.value).getTime() / 1000);
    if (!Number.isFinite(ep) || ep < 1600000000){ showToast('Invalid date/time'); return; }
    approveUnindexedPlacement(bootId, ep);
  }

  async function discardUnindexedSession(bootId){
    const host = (typeof getHost === 'function') ? getHost() : '';
    if (!host) return;
    if (!confirm('Discard un-indexed session ' + bootId + ' permanently?')) return;
    const s = unindexedSessions[bootId];
    const delKeys = (s && Array.isArray(s.nodeKeys) && s.nodeKeys.length) ? s.nodeKeys : [bootId];
    await Promise.all(delKeys.map(nk =>
      fetch('https://' + host + '/unindexed/' + encodeURIComponent(nk) + '.json' + getFbAuthParam(), { method: 'DELETE' }).catch(() => {})
    ));
    delete unindexedSessions[bootId];
    renderUnindexedRecoveryCard();
    showToast('Discarded un-indexed session ' + bootId);
  }

  function triggerEspUnindexedMatch(){
    if (typeof sendCloudCommand !== 'function'){ showToast('Cloud queue unavailable'); return; }
    sendCloudCommand({ action: 'matchUnindexed' }, 'Running un-indexed time-match baseline on ESP32…', 'home-actions');
    setTimeout(() => { fetchUnindexedSessions(); fetchHwEvents(); }, 4500);
  }

  async function askGeminiForUnindexed(bootId){
    const outEl = document.getElementById('unidx-ai-' + bootId);
    const s = unindexedSessions[bootId];
    if (!s || !outEl) return;
    const apiKey = (typeof getGeminiApiKey === 'function') ? getGeminiApiKey() : '';
    if (!apiKey){
      showToast('Set your free Gemini API key on the Home tab first');
      return;
    }
    const preds = unindexedPredictions[bootId] || [];
    const allPts = (s.points || []).slice().sort((a, b) => a.relSec - b.relSec);
    const gStride = Math.max(1, Math.floor(allPts.length / 36));
    const pts = allPts.filter((_, i) => i % gStride === 0 || i === allPts.length - 1);
    outEl.textContent = 'Asking Gemini Flash to evaluate slope & boundary fit…';
    const prompt =
      'You are a time-series signal analyst helping place un-indexed ESP32 room temperature/humidity readings into their most likely real timestamp.\n' +
      'Review the un-indexed points, legal time bounds [lastKnownEpoch, uploadEpoch], and the Top 3 mathematical candidates below.\n' +
      'In 3-4 short bullet points (starting with "- "), explain which candidate (#1, #2, or #3) best fits the diurnal temperature/humidity slope and boundary anchors, and mention any caveats so the user can approve or pick a custom time.\n\n' +
      JSON.stringify({ bootId, lastKnownEpoch: s.lastKnownEpoch, uploadEpoch: s.uploadEpoch, samplePoints: pts, mathCandidates: preds });
    try {
      const modelId = (typeof getCachedGeminiModel === 'function' && getCachedGeminiModel()) || 'gemini-3.5-flash-lite';
      const txt = await callGeminiModel(apiKey, modelId, prompt);
      outEl.innerHTML = (typeof formatAiBriefHtml === 'function') ? formatAiBriefHtml(txt) : escapeHtml(txt);
    } catch(err){
      outEl.textContent = 'Gemini assist failed: ' + err.message;
    }
  }


  async function downloadDetailedDiagnosticsJson(){
    const btn = document.getElementById('btn-dl-diag-json');
    if (btn){ btn.disabled = true; btn.textContent = 'Exporting…'; }
    try {
      const host = (typeof getHost === 'function') ? getHost() : '';
      const grab = async (path) => host ? await fetchJsonFast(appendAuthParam('https://' + host + path), 4500) : null;
      const [status, hwEvents, analytics, rollup, hourly48h, perfStats, procTimings, unindexed] = await Promise.all([
        grab('/status.json'),
        grab('/hwEvents.json'),
        grab('/analytics.json'),
        grab('/climateRollup.json'),
        grab('/hourly48h.json'),
        grab('/perfStats.json'),
        grab('/processTimings.json'),
        grab('/unindexed.json')
      ]);
      const report = {
        exportedAt: new Date().toISOString(),
        appVersion: (typeof APP_VERSION !== 'undefined') ? APP_VERSION : '3.18.2',
        firebaseHost: host || null,
        status: status || (typeof lastFetchedStatus !== 'undefined' ? lastFetchedStatus : null),
        hwEvents: hwEvents || window.hwEventsList || [],
        unindexedSessions: unindexed || unindexedSessions || {},
        unindexedPredictions: unindexedPredictions || {},
        analytics: analytics || null,
        climateRollup: rollup || null,
        hourly48h: hourly48h || null,
        perfStats: perfStats || null,
        processTimings: procTimings || null
      };
      const blob = new Blob([JSON.stringify(report, null, 2)], { type: 'application/json' });
      const url = URL.createObjectURL(blob);
      const a = document.createElement('a');
      a.href = url;
      a.download = 'room-logger-diagnostics-' + new Date().toISOString().slice(0, 19).replace(/[:T]/g, '-') + '.json';
      document.body.appendChild(a);
      a.click();
      a.remove();
      setTimeout(() => URL.revokeObjectURL(url), 1500);
      if (typeof showToast === 'function') showToast('Downloaded detailed diagnostics JSON');
    } catch(err) {
      if (typeof showToast === 'function') showToast('Export failed: ' + err.message);
    } finally {
      if (btn){ btn.disabled = false; btn.textContent = 'Download Detailed JSON'; }
    }
  }
  window.downloadDetailedDiagnosticsJson = downloadDetailedDiagnosticsJson;

  // Expose globally
  window.fetchHwEvents = fetchHwEvents;
  window.fetchUnindexedSessions = fetchUnindexedSessions;
  window.approveUnindexedPlacement = approveUnindexedPlacement;
  window.approveCustomUnindexed = approveCustomUnindexed;
  window.discardUnindexedSession = discardUnindexedSession;
  window.triggerEspUnindexedMatch = triggerEspUnindexedMatch;
  window.askGeminiForUnindexed = askGeminiForUnindexed;
  window.solveUnindexedSession = solveUnindexedSession;
  window.renderUnindexedRecoveryCard = renderUnindexedRecoveryCard;

  setTimeout(() => {
    renderHwEventsCard();
    fetchHwEvents();
    fetchUnindexedSessions();
  }, 2400);
})();
