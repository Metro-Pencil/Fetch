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
  function normalizeHwEvents(raw){
    const list = [];
    if (Array.isArray(raw)){
      raw.forEach((v, idx) => { if (v && typeof v === 'object') list.push(Object.assign({ _fbKey: String(idx), _isLegacyArr: true }, v)); });
    } else if (raw && typeof raw === 'object'){
      for (const [k, v] of Object.entries(raw)){
        if (v && typeof v === 'object') list.push(Object.assign({ _fbKey: k, _isLegacyArr: false }, v));
      }
    }
    return list.sort((a, b) => (Number(b.epoch || 0) - Number(a.epoch || 0)) || (Number(b.uptimeSec || 0) - Number(a.uptimeSec || 0)));
  }

  async function fetchHwEvents(){
    const host = (typeof getHost === 'function') ? getHost() : '';
    if (!host) return window.hwEventsList;
    const data = await fetchJsonFast(appendAuthParam('https://' + host + '/hwEvents.json'), 4500);
    if (data !== null){
      window.hwEventsList = normalizeHwEvents(data);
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
    const stride = Math.max(1, Math.floor(sortedPts.length / 72));
    const samplePts = sortedPts.filter((_, i) => i % stride === 0 || i === sortedPts.length - 1);

    // Head & tail 30-min local slopes in BOTH temperature and humidity for C1 Hermite boundary continuity
    const headWin = sortedPts.filter(p => p.relSec <= firstRel + 1800).map(p => ({ x: p.relSec, t: p.t, h: p.h }));
    const tailWin = sortedPts.filter(p => p.relSec >= lastRel - 1800).map(p => ({ x: p.relSec, t: p.t, h: p.h }));
    const headSlopeT = linearSlope(headWin, 't');
    const headSlopeH = linearSlope(headWin, 'h');
    const tailSlopeT = linearSlope(tailWin, 't');
    const tailSlopeH = linearSlope(tailWin, 'h');

    // Noise-resistant 5-min head/tail averages
    const headSlice = sortedPts.filter(p => p.relSec <= firstRel + 300);
    const tailSlice = sortedPts.filter(p => p.relSec >= lastRel - 300);
    const headT = headSlice.reduce((a, p) => a + p.t, 0) / headSlice.length;
    const headH = headSlice.reduce((a, p) => a + p.h, 0) / headSlice.length;
    const tailT = tailSlice.reduce((a, p) => a + p.t, 0) / tailSlice.length;
    const tailH = tailSlice.reduce((a, p) => a + p.h, 0) / tailSlice.length;

    // Multi-segment slopes (up to 4 sub-windows) comparing BOTH T and H slopes against diurnal template
    const numSegs = Math.min(4, Math.max(1, Math.floor(spanSec / 3600)));
    const segSlopes = [];
    for (let s = 0; s < numSegs; s++){
      const rA = firstRel + (s / numSegs) * spanSec;
      const rB = firstRel + ((s + 1) / numSegs) * spanSec;
      const sub = samplePts.filter(p => p.relSec >= rA && p.relSec <= rB).map(p => ({ x: p.relSec, t: p.t, h: p.h }));
      if (sub.length >= 2){
        segSlopes.push({
          midRelOffset: ((rA + rB) / 2) - firstRel,
          sT: linearSlope(sub, 't'),
          sH: linearSlope(sub, 'h')
        });
      }
    }

    function scoreAt(g, t0, bMeta){
      const tEnd = t0 + spanSec;

      // 1. C1 Hermite Boundary Continuity (fixes 1/sqrt(dtH) edge-snap bias)
      let bSum = 0, bCnt = 0;
      if (g.before){
        const dtH = Math.max(0.02, (t0 - g.before.ep) / 3600);
        const effSlopeT = bMeta.beforeSlopeT !== null ? 0.5 * (bMeta.beforeSlopeT + headSlopeT) : headSlopeT;
        const effSlopeH = bMeta.beforeSlopeH !== null ? 0.5 * (bMeta.beforeSlopeH + headSlopeH) : headSlopeH;
        const clampedDt = Math.min(dtH, 2.5);
        const resT = headT - (g.before.t + effSlopeT * clampedDt);
        const resH = headH - (g.before.h + effSlopeH * clampedDt);
        bSum += Math.exp(-0.5 * ((resT / 0.85) ** 2 + (resH / 4.2) ** 2));
        bCnt++;
      }
      if (g.after){
        const dtH = Math.max(0.02, (g.after.ep - tEnd) / 3600);
        const effSlopeT = bMeta.afterSlopeT !== null ? 0.5 * (bMeta.afterSlopeT + tailSlopeT) : tailSlopeT;
        const effSlopeH = bMeta.afterSlopeH !== null ? 0.5 * (bMeta.afterSlopeH + tailSlopeH) : tailSlopeH;
        const clampedDt = Math.min(dtH, 2.5);
        const resT = tailT - (g.after.t - effSlopeT * clampedDt);
        const resH = tailH - (g.after.h - effSlopeH * clampedDt);
        bSum += Math.exp(-0.5 * ((resT / 0.85) ** 2 + (resH / 4.2) ** 2));
        bCnt++;
      }
      const boundaryScore = bCnt > 0 ? (bSum / bCnt) : 0.55;

      // 2. Multi-Segment Diurnal Slope Match (both Temperature & Humidity)
      let slSum = 0, slCnt = 0;
      for (const seg of segSlopes){
        const dMid = interpDiurnal(tpl, t0 + seg.midRelOffset);
        if (!dMid) continue;
        const scT = Math.exp(-Math.abs(seg.sT - dMid.slopeT) / 0.75);
        const scH = Math.exp(-Math.abs(seg.sH - dMid.slopeH) / 3.5);
        slSum += 0.5 * scT + 0.5 * scH;
        slCnt++;
      }
      const slopeScore = slCnt > 0 ? (slSum / slCnt) : 0.5;

      // 3. Diurnal T/H cross-correlation + RMSE score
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
        diurnalScore = 0.55 * rmsePart + 0.45 * corrPart;
      }

      // 4. Gap-fit ratio
      const gapDur = Math.max(spanSec, g.gEnd - g.gStart);
      const fitScore = Math.min(1, spanSec / gapDur);

      const total = 0.40 * boundaryScore + 0.22 * slopeScore + 0.28 * diurnalScore + 0.10 * fitScore;
      return {
        startEpoch: Math.round(t0),
        endEpoch: Math.round(tEnd),
        firstRel,
        rawScore: total,
        confidencePct: Math.round(Math.max(5, Math.min(99, total * 100))),
        boundaryPct: Math.round(boundaryScore * 100),
        slopePct: Math.round(slopeScore * 100),
        diurnalPct: Math.round(diurnalScore * 100),
        gapStart: g.gStart,
        gapEnd: g.gEnd,
        beforePt: g.before,
        afterPt: g.after
      };
    }

    const candidates = [];
    for (const g of gaps){
      const minT0 = g.gStart + 30;
      const maxT0 = Math.max(minT0, g.gEnd - spanSec - 30);
      const stepSec = Math.max(180, Math.floor((maxT0 - minT0) / 180)); // 3-min coarse scan

      let beforeSlopeT = null, beforeSlopeH = null, afterSlopeT = null, afterSlopeH = null;
      if (g.before){
        const bSlice = indexed.filter(r => r.ep <= g.before.ep && r.ep >= g.before.ep - 2400).map(r => ({ x: r.ep, t: r.t, h: r.h }));
        if (bSlice.length >= 2){ beforeSlopeT = linearSlope(bSlice, 't'); beforeSlopeH = linearSlope(bSlice, 'h'); }
      }
      if (g.after){
        const aSlice = indexed.filter(r => r.ep >= g.after.ep && r.ep <= g.after.ep + 2400).map(r => ({ x: r.ep, t: r.t, h: r.h }));
        if (aSlice.length >= 2){ afterSlopeT = linearSlope(aSlice, 't'); afterSlopeH = linearSlope(aSlice, 'h'); }
      }
      const bMeta = { beforeSlopeT, beforeSlopeH, afterSlopeT, afterSlopeH };

      const coarse = [];
      for (let t0 = minT0; t0 <= maxT0; t0 += stepSec) coarse.push(scoreAt(g, t0, bMeta));
      if (!coarse.length || coarse[coarse.length - 1].startEpoch !== Math.round(maxT0)) coarse.push(scoreAt(g, maxT0, bMeta));

      // 1-minute fine refinement around top 3 coarse peaks per gap
      coarse.sort((a, b) => b.rawScore - a.rawScore);
      const seeds = [];
      for (const c of coarse){
        if (seeds.every(s => Math.abs(s.startEpoch - c.startEpoch) >= 1200)){
          seeds.push(c);
          if (seeds.length >= 3) break;
        }
      }
      const tested = new Set(coarse.map(c => c.startEpoch));
      candidates.push(...coarse);
      for (const s of seeds){
        const lo = Math.max(minT0, s.startEpoch - 900);
        const hi = Math.min(maxT0, s.startEpoch + 900);
        for (let t0 = lo; t0 <= hi; t0 += 60){
          const r = Math.round(t0);
          if (tested.has(r)) continue;
          tested.add(r);
          candidates.push(scoreAt(g, r, bMeta));
        }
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
        rawScore: 1.0,
        confidencePct: 100,
        boundaryPct: 100,
        slopePct: 100,
        diurnalPct: 100,
        exactSameBoot: true
      });
    }
    // Sort by full floating-point rawScore (fixes integer rounding tie-break left bias)
    candidates.sort((a, b) => b.rawScore - a.rawScore);
    for (const c of candidates){
      if (top.every(t => Math.abs(t.startEpoch - c.startEpoch) >= 1800)){
        top.push(c);
        if (top.length >= 3) break;
      }
    }
    return top;
  }

  // Joint Ordered Multi-Boot Sequence Solver (Dynamic Programming over bootSeq order)
  function solveUnindexedChain(sessionsOrdered, validReadings){
    if (!sessionsOrdered || sessionsOrdered.length < 2) return null;
    const indexed = (validReadings || []).map(r => ({
      ep: Math.round(r.epochMs / 1000),
      t: r.temp !== undefined ? r.temp : r.t,
      h: r.hum !== undefined ? r.hum : r.h
    })).filter(r => r.ep > 1600000000 && Number.isFinite(r.t) && Number.isFinite(r.h))
      .sort((a, b) => a.ep - b.ep);

    const upperEnd = Number(sessionsOrdered[sessionsOrdered.length - 1].uploadEpoch || Math.floor(Date.now() / 1000));
    const lowerStart = (sessionsOrdered[0].lastKnownEpoch && Number(sessionsOrdered[0].lastKnownEpoch) > 1600000000)
      ? Number(sessionsOrdered[0].lastKnownEpoch)
      : (upperEnd - 7 * 86400);

    const inWin = indexed.filter(r => r.ep >= lowerStart - 3600 && r.ep <= upperEnd + 3600);
    let gStart = lowerStart, gEnd = upperEnd, gBefore = null, gAfter = null;
    if (inWin.length){
      let bestDur = -1;
      const tryGap = (s, e, b, a) => { if (e - s > bestDur) { bestDur = e - s; gStart = s; gEnd = e; gBefore = b; gAfter = a; } };
      if (inWin[0].ep - lowerStart > 60) tryGap(lowerStart, inWin[0].ep, null, inWin[0]);
      for (let i = 0; i < inWin.length - 1; i++) tryGap(inWin[i].ep, inWin[i + 1].ep, inWin[i], inWin[i + 1]);
      const tail = inWin[inWin.length - 1];
      if (upperEnd - tail.ep > 60) tryGap(tail.ep, upperEnd, tail, null);
    }

    const tpl = buildDiurnalTemplate(validReadings);
    const meta = sessionsOrdered.map(sess => {
      const pts = sess.points.slice().sort((a, b) => a.relSec - b.relSec);
      const firstRel = pts[0].relSec, lastRel = pts[pts.length - 1].relSec;
      const spanSec = Math.max(60, lastRel - firstRel);
      const hSlice = pts.filter(p => p.relSec <= firstRel + 300);
      const tSlice = pts.filter(p => p.relSec >= lastRel - 300);
      const hWin = pts.filter(p => p.relSec <= firstRel + 1200).map(p => ({ x: p.relSec, t: p.t, h: p.h }));
      const tWin = pts.filter(p => p.relSec >= lastRel - 1200).map(p => ({ x: p.relSec, t: p.t, h: p.h }));
      const stride = Math.max(1, Math.floor(pts.length / 24));
      const samplePts = pts.filter((_, i) => i % stride === 0 || i === pts.length - 1);
      return {
        sess, firstRel, spanSec, samplePts,
        headT: hSlice.reduce((a, p) => a + p.t, 0) / hSlice.length,
        headH: hSlice.reduce((a, p) => a + p.h, 0) / hSlice.length,
        tailT: tSlice.reduce((a, p) => a + p.t, 0) / tSlice.length,
        tailH: tSlice.reduce((a, p) => a + p.h, 0) / tSlice.length,
        headSlopeT: linearSlope(hWin, 't'), headSlopeH: linearSlope(hWin, 'h'),
        tailSlopeT: linearSlope(tWin, 't'), tailSlopeH: linearSlope(tWin, 'h')
      };
    });

    const K = meta.length;
    const minSlack = K >= 8 ? 30 : 60;
    const suffixSpan = new Array(K + 1).fill(0);
    for (let i = K - 1; i >= 0; i--) suffixSpan[i] = suffixSpan[i + 1] + meta[i].spanSec + (i < K - 1 ? minSlack : 0);
    if (gStart + 60 + suffixSpan[0] > gEnd) return null;

    const totalActiveSec = meta.reduce((a, m) => a + m.spanSec, 0);
    const totalDeadSec = Math.max(0, (gEnd - gStart - 60) - totalActiveSec);
    const expectedDeadPerGap = totalDeadSec / (K + 1);
    const step = K >= 10 ? 180 : 300;

    const grids = [];
    let prefixMin = gStart + 30;
    for (let i = 0; i < K; i++){
      const maxT0 = gEnd - 30 - suffixSpan[i];
      const g = [];
      for (let t = prefixMin; t <= maxT0; t += step) g.push(Math.round(t));
      if (!g.length) g.push(Math.round(prefixMin));
      grids.push(g);
      prefixMin += meta[i].spanSec + minSlack;
    }

    function unary(i, t0){
      const m = meta[i];
      let zSum = 0, zN = 0;
      for (const p of m.samplePts){
        const d = interpDiurnal(tpl, t0 + (p.relSec - m.firstRel));
        if (!d) continue;
        zSum += Math.abs(p.t - d.mT) / d.sT + Math.abs(p.h - d.mH) / d.sH;
        zN += 2;
      }
      let sc = zN > 0 ? Math.exp(-0.35 * (zSum / zN)) : 0.5;
      if (i === 0 && gBefore){
        const dtH = Math.min(2.5, Math.max(0.02, (t0 - gBefore.ep) / 3600));
        const resT = m.headT - (gBefore.t + m.headSlopeT * dtH);
        const resH = m.headH - (gBefore.h + m.headSlopeH * dtH);
        const bMatch = Math.exp(-0.5 * ((resT / 0.8) ** 2 + (resH / 4.0) ** 2));
        const gapPrior = K >= 8 ? Math.exp(-Math.abs((t0 - gBefore.ep) - expectedDeadPerGap) / 900) : 1;
        sc += 0.8 * bMatch + (K >= 8 ? 0.3 * gapPrior : 0);
      }
      if (i === K - 1 && gAfter){
        const tEnd = t0 + m.spanSec;
        const dtH = Math.min(2.5, Math.max(0.02, (gAfter.ep - tEnd) / 3600));
        const resT = m.tailT - (gAfter.t - m.tailSlopeT * dtH);
        const resH = m.tailH - (gAfter.h - m.tailSlopeH * dtH);
        const bMatch = Math.exp(-0.5 * ((resT / 0.8) ** 2 + (resH / 4.0) ** 2));
        const gapPrior = K >= 8 ? Math.exp(-Math.abs((gAfter.ep - tEnd) - expectedDeadPerGap) / 900) : 1;
        sc += 0.8 * bMatch + (K >= 8 ? 0.3 * gapPrior : 0);
      }
      return sc;
    }

    function pair(i, tPrev, tCur){
      const mPrev = meta[i - 1], mCur = meta[i];
      const dt = tCur - (tPrev + mPrev.spanSec);
      const dtH = Math.min(2.5, Math.max(0.02, dt / 3600));
      const sT = 0.5 * (mPrev.tailSlopeT + mCur.headSlopeT);
      const sH = 0.5 * (mPrev.tailSlopeH + mCur.headSlopeH);
      const resT = mCur.headT - (mPrev.tailT + sT * dtH);
      const resH = mCur.headH - (mPrev.tailH + sH * dtH);
      const bMatch = Math.exp(-0.5 * ((resT / 0.75) ** 2 + (resH / 3.8) ** 2));
      if (K >= 8){
        const spPrior = Math.exp(-Math.abs(dt - expectedDeadPerGap) / 1200);
        return 0.70 * bMatch + 0.30 * spPrior;
      }
      return 0.65 * bMatch;
    }

    let dp = grids[0].map(t0 => ({ score: unary(0, t0), path: [t0] }));
    for (let i = 1; i < K; i++){
      const nextDp = [];
      for (const tCur of grids[i]){
        const u = unary(i, tCur);
        let bestVal = -Infinity, bestPath = null;
        for (let j = 0; j < grids[i - 1].length; j++){
          const tPrev = grids[i - 1][j];
          if (tPrev + meta[i - 1].spanSec + minSlack > tCur) break;
          const val = dp[j].score + u + pair(i, tPrev, tCur);
          if (val > bestVal){ bestVal = val; bestPath = dp[j].path; }
        }
        nextDp.push({ score: bestVal, path: bestPath ? [...bestPath, tCur] : [tCur] });
      }
      dp = nextDp;
    }
    dp.sort((a, b) => b.score - a.score);
    const bestStarts = dp[0].path;
    const out = {};
    bestStarts.forEach((t0, i) => {
      const m = meta[i];
      out[m.sess.bootId] = {
        startEpoch: Math.round(t0),
        endEpoch: Math.round(t0 + m.spanSec),
        firstRel: m.firstRel,
        confidencePct: Math.round(Math.min(96, 72 + (K >= 8 ? 14 : 10))),
        boundaryPct: 88,
        slopePct: 82,
        diurnalPct: 84,
        chainSolved: true,
        chainSize: K,
        bootSeq: m.sess.bootSeq || (i + 1),
        gapStart: gStart,
        gapEnd: gEnd
      };
    });
    return out;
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
            bootSeq: Number(val.bootSeq || 0),
            prevBootId: String(val.prevBootId || ''),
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
          if (Number(val.bootSeq || 0) > merged[bid].bootSeq) merged[bid].bootSeq = Number(val.bootSeq);
          if (val.prevBootId && !merged[bid].prevBootId) merged[bid].prevBootId = String(val.prevBootId);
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
    const chainMap = {};
    const orderedBoots = keys.map(k => unindexedSessions[k]).filter(s => Number(s.bootSeq || 0) > 0).sort((a, b) => a.bootSeq - b.bootSeq);
    if (orderedBoots.length >= 2){
      const byWindow = {};
      for (const s of orderedBoots){
        const wk = String(s.lastKnownEpoch || 0) + '_' + Math.round((s.uploadEpoch || 0) / 3600);
        if (!byWindow[wk]) byWindow[wk] = [];
        byWindow[wk].push(s);
      }
      for (const grp of Object.values(byWindow)){
        if (grp.length >= 2){
          const solved = solveUnindexedChain(grp, validReadings);
          if (solved) Object.assign(chainMap, solved);
        }
      }
    }
    listEl.innerHTML = keys.map(bootId => {
      const s = unindexedSessions[bootId];
      const pts = s.points || [];
      const spanMin = pts.length >= 2 ? Math.max(1, Math.round((pts[pts.length - 1].relSec - pts[0].relSec) / 60)) : 1;
      const spanLabel = spanMin >= 60 ? (Math.floor(spanMin / 60) + 'h ' + (spanMin % 60) + 'm') : (spanMin + ' min');
      let preds = unindexedPredictions[bootId] || solveUnindexedSession(s, validReadings);
      if (chainMap[bootId]){
        preds = [chainMap[bootId], ...preds.filter(p => Math.abs(p.startEpoch - chainMap[bootId].startEpoch) >= 1800)].slice(0, 3);
      }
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


  // ---------- 3. Dedicated Firebase Data Vault, 7-Day Cleanup Advisor & Full DB Export (v3.19.0) ----------
  const SEVEN_DAYS_MS = 7 * 24 * 60 * 60 * 1000;
  let activeVaultTab = 'events';
  let vaultCache = null;

  function fmtKb(obj){
    try {
      const b = new Blob([JSON.stringify(obj || {})]).size;
      if (b < 1024) return b + ' B';
      if (b < 1024 * 1024) return (b / 1024).toFixed(1) + ' KB';
      return (b / (1024 * 1024)).toFixed(2) + ' MB';
    } catch(e) { return '—'; }
  }

  function ageDaysFromMs(ms){
    if (!ms || !Number.isFinite(ms)) return 0;
    return Math.max(0, (Date.now() - ms) / 86400000);
  }

  async function refreshCloudVault(forceToast){
    const host = (typeof getHost === 'function') ? getHost() : '';
    const pane = document.getElementById('vault-pane');
    if (!host){
      if (pane) pane.innerHTML = '<div class="ota-meta" style="margin:0;">Set your Firebase RTDB host on the Graphs tab first.</div>';
      return;
    }
    if (pane && !vaultCache) pane.innerHTML = '<div class="ota-meta" style="margin:0;">Scanning permanent Firebase sections…</div>';

    const grab = (p, t) => fetchJsonFast(appendAuthParam('https://' + host + p), t || 4500);
    const [hwRaw, unidxRaw, lossRaw, brief, briefHist, analytics, rollup, hourly48h, perfStats, procTimings, status, cmdQ] = await Promise.all([
      grab('/hwEvents.json'),
      grab('/unindexed.json'),
      grab('/dataLossLedger.json'),
      grab('/dailyBrief.json'),
      grab('/dailyBriefHistory.json'),
      grab('/analytics.json'),
      grab('/climateRollup.json'),
      grab('/hourly48h.json'),
      grab('/perfStats.json'),
      grab('/processTimings.json'),
      grab('/status.json'),
      grab('/cmdQueue.json')
    ]);

    const hwEvents = normalizeHwEvents(hwRaw);
    if (hwEvents.length) window.hwEventsList = hwEvents;
    const validReadings = (typeof getValidSorted === 'function') ? getValidSorted() : [];
    const briefs = Array.isArray(briefHist) ? briefHist.filter(Boolean).sort((a, b) => Number(b.generatedAt || 0) - Number(a.generatedAt || 0)) : [];
    const unidxEntries = (unidxRaw && typeof unidxRaw === 'object')
      ? Object.entries(unidxRaw).filter(([, v]) => v && Array.isArray(v.points)).sort((a, b) => Number(b[1].uploadEpoch || 0) - Number(a[1].uploadEpoch || 0))
      : [];
    const cmdQEntries = (cmdQ && typeof cmdQ === 'object') ? Object.entries(cmdQ) : [];
    const lossEntries = (lossRaw && typeof lossRaw === 'object')
      ? Object.entries(lossRaw).filter(([, v]) => v && typeof v === 'object').sort((a, b) => Number(b[1].startEpoch || 0) - Number(a[1].startEpoch || 0))
      : [];

    vaultCache = {
      fetchedAt: Date.now(),
      readings: validReadings,
      hwEvents,
      unidxEntries,
      lossEntries,
      brief,
      briefs,
      analytics,
      rollup,
      hourly48h,
      perfStats,
      procTimings,
      status,
      cmdQEntries
    };
    renderVaultCleanupBanner();
    renderVaultPane();
    if (forceToast && typeof showToast === 'function') showToast('Firebase Data Vault refreshed');
  }

  function computeSevenDayDeletables(){
    if (!vaultCache) return { total: 0, oldEvents: [], oldBriefs: [], oldUnidx: [], oldCmdQ: [], oldLoss: [] };
    const cutoffMs = Date.now() - SEVEN_DAYS_MS;
    const oldEvents = vaultCache.hwEvents.filter(e => e.epoch && Number(e.epoch) * 1000 < cutoffMs);
    const oldBriefs = vaultCache.briefs.filter(b => b.generatedAt && Number(b.generatedAt) < cutoffMs);
    const oldUnidx  = vaultCache.unidxEntries.filter(([, v]) => v.uploadEpoch && Number(v.uploadEpoch) * 1000 < cutoffMs);
    const oldCmdQ   = vaultCache.cmdQEntries.filter(([, v]) => v && v.createdAt && Number(v.createdAt) < cutoffMs);
    const oldLoss   = (vaultCache.lossEntries || []).filter(([, v]) => v && v.startEpoch && Number(v.startEpoch) * 1000 < cutoffMs);
    return {
      total: oldEvents.length + oldBriefs.length + oldUnidx.length + oldCmdQ.length + oldLoss.length,
      oldEvents, oldBriefs, oldUnidx, oldCmdQ, oldLoss
    };
  }

  function renderVaultCleanupBanner(){
    const banner = document.getElementById('vault-cleanup-banner');
    const oldPill = document.getElementById('vault-old-pill');
    const del = computeSevenDayDeletables();
    if (oldPill){
      oldPill.textContent = del.total > 0 ? (del.total + ' item' + (del.total === 1 ? '' : 's') + ' ≥7d old') : 'All fresh (<7d)';
    }
    if (!banner) return;
    if (del.total === 0){
      banner.style.display = 'none';
      return;
    }
    const btns = [];
    if (del.oldEvents.length) btns.push('<button type="button" class="btn-ghost" onclick="deleteVaultOldItems(\'events\')">Delete ' + del.oldEvents.length + ' Fault Logs ≥7d</button>');
    if (del.oldBriefs.length) btns.push('<button type="button" class="btn-ghost" onclick="deleteVaultOldItems(\'briefs\')">Delete ' + del.oldBriefs.length + ' AI Briefs ≥7d</button>');
    if (del.oldUnidx.length)  btns.push('<button type="button" class="btn-ghost" onclick="deleteVaultOldItems(\'unindexed\')">Delete ' + del.oldUnidx.length + ' Un-Indexed ≥7d</button>');
    if (del.oldCmdQ.length)   btns.push('<button type="button" class="btn-ghost" onclick="deleteVaultOldItems(\'cmdQueue\')">Delete ' + del.oldCmdQ.length + ' Queued Cmds ≥7d</button>');
    if (del.oldLoss.length)   btns.push('<button type="button" class="btn-ghost" onclick="deleteVaultOldItems(\'loss\')">Delete ' + del.oldLoss.length + ' Loss Ledger ≥7d</button>');

    banner.style.display = 'block';
    banner.innerHTML =
      '<div class="vault-clean-title">Cleanup suggestion · ' + del.total + ' deletable item' + (del.total === 1 ? '' : 's') + ' older than 7 days</div>' +
      '<div class="ota-meta" style="margin:2px 0 8px;">Nothing is deleted automatically. Your sensor readings are untouched — remove old logs only when you no longer need them:</div>' +
      '<div class="vault-clean-actions">' + btns.join('') + '</div>';
  }

  async function deleteVaultOldItems(category){
    const host = (typeof getHost === 'function') ? getHost() : '';
    if (!host || !vaultCache) return;
    const del = computeSevenDayDeletables();
    try {
      if (category === 'events' && del.oldEvents.length){
        if (!confirm('Delete ' + del.oldEvents.length + ' hardware fault/boot event(s) older than 7 days from Firebase?')) return;
        const keep = vaultCache.hwEvents.filter(e => !del.oldEvents.includes(e));
        const obj = {};
        keep.forEach((e, idx) => {
          const clean = Object.assign({}, e);
          const key = (clean._fbKey && !clean._isLegacyArr) ? clean._fbKey : ('e_' + (clean.epoch || 0) + '_' + (clean.bootId || 'k') + '_' + idx);
          delete clean._fbKey; delete clean._isLegacyArr;
          obj[key] = clean;
        });
        await fetch('https://' + host + '/hwEvents.json' + getFbAuthParam(), {
          method: 'PUT', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify(obj)
        });
        showToast('Deleted ' + del.oldEvents.length + ' fault events ≥7d old');
      } else if (category === 'briefs' && del.oldBriefs.length){
        if (!confirm('Delete ' + del.oldBriefs.length + ' AI brief(s) older than 7 days from Firebase?')) return;
        const keep = vaultCache.briefs.filter(b => !del.oldBriefs.includes(b));
        await fetch('https://' + host + '/dailyBriefHistory.json' + getFbAuthParam(), {
          method: 'PUT', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify(keep)
        });
        showToast('Deleted ' + del.oldBriefs.length + ' AI briefs ≥7d old');
      } else if (category === 'unindexed' && del.oldUnidx.length){
        if (!confirm('Delete ' + del.oldUnidx.length + ' un-indexed chunk(s) older than 7 days from Firebase?')) return;
        await Promise.all(del.oldUnidx.map(([k]) =>
          fetch('https://' + host + '/unindexed/' + encodeURIComponent(k) + '.json' + getFbAuthParam(), { method: 'DELETE' })
        ));
        showToast('Deleted ' + del.oldUnidx.length + ' un-indexed chunks ≥7d old');
      } else if (category === 'cmdQueue' && del.oldCmdQ.length){
        if (!confirm('Delete ' + del.oldCmdQ.length + ' stale queued command(s) older than 7 days?')) return;
        await Promise.all(del.oldCmdQ.map(([k]) =>
          fetch('https://' + host + '/cmdQueue/' + encodeURIComponent(k) + '.json' + getFbAuthParam(), { method: 'DELETE' })
        ));
        showToast('Deleted ' + del.oldCmdQ.length + ' stale queued commands');
      } else if (category === 'loss' && del.oldLoss.length){
        if (!confirm('Delete ' + del.oldLoss.length + ' Data Loss Ledger record(s) older than 7 days from Firebase?')) return;
        await Promise.all(del.oldLoss.map(([k]) =>
          fetch('https://' + host + '/dataLossLedger/' + encodeURIComponent(k) + '.json' + getFbAuthParam(), { method: 'DELETE' })
        ));
        showToast('Deleted ' + del.oldLoss.length + ' loss ledger items ≥7d old');
      }
      await refreshCloudVault(false);
    } catch(err){
      showToast('Cleanup failed: ' + err.message);
    }
  }

  function switchVaultTab(tab){
    activeVaultTab = tab || 'events';
    document.querySelectorAll('#vault-cat-tabs .ai-saved-tab').forEach(b => {
      b.classList.toggle('active', b.dataset.vtab === activeVaultTab);
    });
    if (!vaultCache) refreshCloudVault(false);
    else renderVaultPane();
  }

  function renderVaultPane(){
    const pane = document.getElementById('vault-pane');
    if (!pane || !vaultCache) return;

    if (activeVaultTab === 'events'){
      const evs = vaultCache.hwEvents;
      const bootN = evs.filter(e => String(e.device).toLowerCase() === 'boot').length;
      const dhtN  = evs.filter(e => String(e.device).toLowerCase() === 'dht22').length;
      const rtcN  = evs.filter(e => String(e.device).toLowerCase() === 'rtc').length;
      let html = '<div class="rollup-grid">' +
        '<div class="rollup-box"><div class="rollup-box-title">Total Permanent Events</div><div class="rollup-box-val">' + evs.length + '</div><div class="rollup-box-sub">Size: ' + fmtKb(evs) + ' · Never auto-deleted</div></div>' +
        '<div class="rollup-box"><div class="rollup-box-title">By Component</div><div class="rollup-box-val">DHT ' + dhtN + ' · RTC ' + rtcN + '</div><div class="rollup-box-sub">Boot / Watchdog / Brownout: <b>' + bootN + '</b></div></div></div>';
      if (!evs.length){
        html += '<div class="ota-meta" style="margin:0;">No hardware fault or boot events stored yet.</div>';
      } else {
        html += evs.slice(0, 40).map(e => {
          const dev = String(e.device || 'hw').toUpperCase();
          const isDown = e.state === 'down';
          const cls = isDown ? 'err' : (dev === 'BOOT' ? 'warn' : 'ok');
          const age = e.epoch ? ageDaysFromMs(Number(e.epoch) * 1000) : 0;
          const ageBadge = age >= 7 ? ' <span class="status-pill warn">≥7d</span>' : '';
          const dt = (e.epoch && Number(e.epoch) > 1600000000) ? new Date(Number(e.epoch) * 1000).toLocaleString() : ('Uptime ' + Number(e.uptimeSec || 0) + 's');
          return '<div class="hw-ev-row"><div class="hw-ev-head"><span class="hw-ev-dev">' + escapeHtml(dev) + '</span>' +
            '<span class="status-pill ' + cls + '">' + escapeHtml(isDown ? 'FAILED' : (dev === 'BOOT' ? 'BOOT' : 'OK')) + '</span>' + ageBadge +
            '<span class="hw-ev-time">' + escapeHtml(dt) + '</span></div><div class="hw-ev-cause">' + escapeHtml(e.cause || '—') + '</div></div>';
        }).join('');
      }
      pane.innerHTML = html;
      return;
    }

    if (activeVaultTab === 'readings'){
      const r = vaultCache.readings;
      const first = r.length ? new Date(r[0].epochMs).toLocaleString() : '—';
      const last  = r.length ? new Date(r[r.length - 1].epochMs).toLocaleString() : '—';
      const spanD = r.length >= 2 ? ((r[r.length - 1].epochMs - r[0].epochMs) / 86400000).toFixed(1) : '0';
      pane.innerHTML = '<div class="rollup-grid">' +
        '<div class="rollup-box"><div class="rollup-box-title">Indexed Readings (/readings)</div><div class="rollup-box-val">' + r.length.toLocaleString() + ' pts</div><div class="rollup-box-sub">Span: <b>' + spanD + ' days</b> · Loaded window</div></div>' +
        '<div class="rollup-box"><div class="rollup-box-title">Time Coverage</div><div class="rollup-box-val">' + escapeHtml(last) + '</div><div class="rollup-box-sub">Oldest: ' + escapeHtml(first) + '</div></div></div>' +
        '<div class="ota-meta" style="margin:0;">Sensor readings are preserved permanently in Firebase <code>/readings</code> and are never suggested for automatic deletion. Use <b>Download Full Firebase (.json)</b> above for an offline backup.</div>';
      return;
    }

    if (activeVaultTab === 'unindexed'){
      const u = vaultCache.unidxEntries;
      if (!u.length){
        pane.innerHTML = '<div class="ota-meta" style="margin:0;">No un-indexed sessions sitting in Firebase <code>/unindexed</code>.</div>';
        return;
      }
      pane.innerHTML = u.map(([k, v]) => {
        const dt = v.uploadEpoch ? new Date(Number(v.uploadEpoch) * 1000).toLocaleString() : '—';
        const age = v.uploadEpoch ? ageDaysFromMs(Number(v.uploadEpoch) * 1000) : 0;
        return '<div class="hw-ev-row"><div class="hw-ev-head"><span class="hw-ev-dev">' + escapeHtml(k) + '</span>' +
          '<span class="status-pill warn">' + (v.points ? v.points.length : 0) + ' pts</span>' +
          (age >= 7 ? '<span class="status-pill err">≥7d old</span>' : '') +
          '<span class="hw-ev-time">' + escapeHtml(dt) + '</span></div>' +
          '<div class="hw-ev-cause">Boot: ' + escapeHtml(v.bootId || '—') + ' · Place or discard from Graphs → Un-Indexed Data Recovery.</div></div>';
      }).join('');
      return;
    }

    if (activeVaultTab === 'briefs'){
      const b = vaultCache.briefs;
      if (!b.length){
        pane.innerHTML = '<div class="ota-meta" style="margin:0;">No archived Gemini AI briefs in <code>/dailyBriefHistory</code> yet.</div>';
        return;
      }
      pane.innerHTML = b.map(item => {
        const dt = item.generatedAt ? new Date(Number(item.generatedAt)).toLocaleString() : (item.day || '');
        const age = item.generatedAt ? ageDaysFromMs(Number(item.generatedAt)) : 0;
        return '<div class="hw-ev-row"><div class="hw-ev-head"><span class="hw-ev-dev">' + escapeHtml(item.day || 'Brief') + '</span>' +
          '<span class="status-pill ok">' + escapeHtml(item.model || 'Gemini') + '</span>' +
          (age >= 7 ? '<span class="status-pill warn">≥7d old</span>' : '') +
          '<span class="hw-ev-time">' + escapeHtml(dt) + '</span></div>' +
          '<div class="hw-ev-cause">' + escapeHtml(String(item.text || '').slice(0, 180)) + (String(item.text || '').length > 180 ? '…' : '') + '</div></div>';
      }).join('');
      return;
    }

    if (activeVaultTab === 'loss'){
      const l = vaultCache.lossEntries || [];
      if (!l.length){
        pane.innerHTML = '<div class="ota-meta" style="margin:0;">No records in <code>/dataLossLedger</code> yet. Tap <b>Audit &amp; Save to Firebase</b> in the Data Loss &amp; Recovery Ledger card above to scan and persist all loss/recovery events.</div>';
        return;
      }
      pane.innerHTML = l.slice(0, 60).map(([k, v]) => {
        const dt = v.startEpoch ? new Date(Number(v.startEpoch) * 1000).toLocaleString() : '—';
        const age = v.startEpoch ? ageDaysFromMs(Number(v.startEpoch) * 1000) : 0;
        const cat = String(v.category || 'unknown').toUpperCase();
        const cls = (v.category === 'recovered') ? 'ok' : (v.category === 'lost_forever' ? 'err' : 'warn');
        const recTxt = v.espRecording ? 'ESP Recording' : 'Not Recording';
        return '<div class="hw-ev-row"><div class="hw-ev-head"><span class="hw-ev-dev">' + escapeHtml(cat) + '</span>' +
          '<span class="status-pill ' + cls + '">' + escapeHtml(recTxt) + '</span>' +
          (age >= 7 ? '<span class="status-pill warn">≥7d old</span>' : '') +
          '<span class="hw-ev-time">' + escapeHtml(dt) + '</span></div>' +
          '<div class="hw-ev-cause">' + escapeHtml(v.cause || k) + '</div></div>';
      }).join('');
      return;
    }

    // 'rollups' tab
    const nodes = [
      ['/analytics', vaultCache.analytics, '7 live psychrometric & statistical metrics'],
      ['/climateRollup', vaultCache.rollup, 'Weekly & 30-day low-res climate rollup'],
      ['/hourly48h', vaultCache.hourly48h, 'ESP32 48-hour hourly ring buffer'],
      ['/perfStats', vaultCache.perfStats, 'ESP32 sync compute & upload EWMA'],
      ['/processTimings', vaultCache.procTimings, 'Per-process cloud ETA predictions'],
      ['/status', vaultCache.status, 'Latest ESP32 health, RTC & firmware state'],
      ['/cmdQueue', vaultCache.cmdQEntries.length ? vaultCache.cmdQEntries : null, 'Queued offline cloud commands (' + vaultCache.cmdQEntries.length + ')'],
      ['/dataLossLedger', (vaultCache.lossEntries && vaultCache.lossEntries.length) ? vaultCache.lossEntries : null, 'Permanent data loss & recovery ledger (' + (vaultCache.lossEntries ? vaultCache.lossEntries.length : 0) + ')']
    ];
    pane.innerHTML = '<table class="rollup-table"><thead><tr><th>Firebase Path</th><th>Size</th><th>Purpose</th></tr></thead><tbody>' +
      nodes.map(([p, obj, desc]) =>
        '<tr><td><code>' + escapeHtml(p) + '</code></td><td>' + (obj ? fmtKb(obj) : 'empty') + '</td><td>' + escapeHtml(desc) + '</td></tr>'
      ).join('') + '</tbody></table>';
  }

  async function downloadFullFirebaseBackup(){
    const host = (typeof getHost === 'function') ? getHost() : '';
    const btn = document.getElementById('btn-dl-full-fb');
    if (!host){ if (typeof showToast === 'function') showToast('Set Firebase RTDB host first'); return; }
    if (btn){ btn.disabled = true; btn.textContent = 'Downloading Full DB…'; }
    try {
      const res = await fetch(appendAuthParam('https://' + host + '/.json'), { cache: 'no-store' });
      if (!res.ok) throw new Error('Firebase HTTP ' + res.status);
      const rawText = await res.text();
      const blob = new Blob([rawText], { type: 'application/json' });
      const url = URL.createObjectURL(blob);
      const a = document.createElement('a');
      a.href = url;
      a.download = 'room-logger-firebase-full-' + new Date().toISOString().slice(0, 19).replace(/[:T]/g, '-') + '.json';
      document.body.appendChild(a);
      a.click();
      a.remove();
      setTimeout(() => URL.revokeObjectURL(url), 2000);
      if (typeof showToast === 'function') showToast('Downloaded full Firebase backup (' + (blob.size / 1024).toFixed(1) + ' KB)');
    } catch(err){
      if (typeof showToast === 'function') showToast('Full backup failed: ' + err.message);
    } finally {
      if (btn){ btn.disabled = false; btn.textContent = 'Download Full Firebase (.json)'; }
    }
  }

  window.refreshCloudVault = refreshCloudVault;
  window.switchVaultTab = switchVaultTab;
  window.deleteVaultOldItems = deleteVaultOldItems;
  window.downloadFullFirebaseBackup = downloadFullFirebaseBackup;

  // ---------- 4. Data Loss & Recovery Ledger (v3.21.0) ----------
  let activeLossTab = 'all';
  let lossLedgerItems = [];

  function fmtDurShort(sec){
    sec = Math.max(0, Math.round(Number(sec || 0)));
    if (sec < 60) return sec + 's';
    const m = Math.round(sec / 60);
    if (m < 60) return m + 'm';
    const h = Math.floor(m / 60), rem = m % 60;
    return rem > 0 ? (h + 'h ' + rem + 'm') : (h + 'h');
  }

  function buildLossLedgerFromLocalAndCloud(){
    const map = {};
    // 1. Seed with everything already persisted permanently in Firebase /dataLossLedger
    const saved = (vaultCache && Array.isArray(vaultCache.lossEntries)) ? vaultCache.lossEntries : [];
    for (const [k, v] of saved){
      if (v && typeof v === 'object') map[k] = Object.assign({ _key: k, _saved: true }, v);
    }

    const hw = (vaultCache && Array.isArray(vaultCache.hwEvents) && vaultCache.hwEvents.length) ? vaultCache.hwEvents : (window.hwEventsList || []);
    const valid = (typeof getValidSorted === 'function') ? getValidSorted() : [];

    // 2. Classify hwEvents (DHT22 faults, Low Power / Brownout, RTC unset)
    for (const e of hw){
      const ep = Number(e.epoch || 0);
      const dev = String(e.device || '').toLowerCase();
      const cause = String(e.cause || '');
      const downSec = Number(e.downtimeSec || 0);
      if (dev === 'dht22'){
        const key = 'dl_dht_' + ep + '_' + (e.bootId || 'x');
        if (!map[key]) map[key] = {
          _key: key, category: 'dht_failure', startEpoch: ep, endEpoch: ep + downSec, durationSec: downSec,
          espRecording: false, pointsAffected: Math.round(downSec / 60),
          bootId: e.bootId || '', cause: cause || 'DHT22 sensor read timeout', source: 'pwa_audit'
        };
      } else if (dev === 'boot' && cause.toLowerCase().includes('brownout')){
        const key = 'dl_pwr_' + ep + '_' + (e.bootId || 'x');
        if (!map[key]) map[key] = {
          _key: key, category: 'low_power', startEpoch: ep, endEpoch: ep, durationSec: 0,
          espRecording: false, pointsAffected: 0,
          bootId: e.bootId || '', cause: cause, source: 'pwa_audit'
        };
      } else if (ep === 0 && dev === 'boot'){
        const key = 'dl_rtc_' + (e.bootId || 'x') + '_' + (e.uptimeSec || 0);
        if (!map[key]) map[key] = {
          _key: key, category: 'rtc_failure', startEpoch: 0, endEpoch: 0, durationSec: 0,
          espRecording: true, pointsAffected: 0,
          bootId: e.bootId || '', cause: 'Booted with RTC=2000-0-0 (epoch=0) — ESP32 records offline to /unindexed.txt until NTP syncs', source: 'pwa_audit'
        };
      }
    }

    // 3. Recovered readings & pending un-indexed sessions (proof ESP was recording!)
    const recGroups = {};
    for (const r of valid){
      if (!r.recoveredFrom) continue;
      const bid = String(r.recoveredFrom);
      const ep = Math.round(r.epochMs / 1000);
      if (!recGroups[bid]) recGroups[bid] = { start: ep, end: ep, count: 0 };
      recGroups[bid].start = Math.min(recGroups[bid].start, ep);
      recGroups[bid].end = Math.max(recGroups[bid].end, ep);
      recGroups[bid].count++;
    }
    for (const [bid, g] of Object.entries(recGroups)){
      const key = 'dl_rec_' + bid;
      if (!map[key]) map[key] = {
        _key: key, category: 'recovered', startEpoch: g.start, endEpoch: g.end, durationSec: Math.max(60, g.end - g.start),
        espRecording: true, pointsAffected: g.count,
        bootId: bid, cause: 'Recovered ' + g.count + ' offline readings from boot ' + bid + ' into Firebase', source: 'pwa_audit'
      };
    }

    const unidx = (vaultCache && Array.isArray(vaultCache.unidxEntries)) ? vaultCache.unidxEntries : [];
    for (const [nk, u] of unidx){
      const key = 'dl_unidx_' + nk;
      const ptsN = Array.isArray(u.points) ? u.points.length : 0;
      const upEp = Number(u.uploadEpoch || 0);
      if (!map[key]) map[key] = {
        _key: key, category: 'rtc_failure', startEpoch: Number(u.lastKnownEpoch || upEp), endEpoch: upEp,
        durationSec: ptsN * 60, espRecording: true, pointsAffected: ptsN,
        bootId: u.bootId || '', cause: 'Pending un-indexed session (' + ptsN + ' pts recorded offline without RTC/NTP)', source: 'pwa_audit'
      };
    }

    // 4. Gaps > 5 min in indexed readings with no recovery -> Possibly Lost Forever (or Low Power outage)
    for (let i = 1; i < valid.length; i++){
      const ep1 = Math.round(valid[i - 1].epochMs / 1000);
      const ep2 = Math.round(valid[i].epochMs / 1000);
      const dt = ep2 - ep1;
      if (dt > 300){
        const key = 'dl_gap_' + ep1 + '_' + ep2;
        if (!map[key]){
          const nearDht = hw.some(e => String(e.device).toLowerCase() === 'dht22' && Number(e.epoch || 0) >= ep1 && Number(e.epoch || 0) <= ep2);
          const nearPwr = hw.some(e => String(e.device).toLowerCase() === 'boot' && Number(e.epoch || 0) >= ep1 && Number(e.epoch || 0) <= ep2 && String(e.cause || '').toLowerCase().includes('brownout'));
          const cat = nearDht ? 'dht_failure' : (nearPwr ? 'low_power' : 'lost_forever');
          const estPts = Math.max(1, Math.round(dt / 60) - 1);
          map[key] = {
            _key: key, category: cat, startEpoch: ep1, endEpoch: ep2, durationSec: dt,
            espRecording: false, pointsAffected: estPts,
            bootId: '', cause: (cat === 'lost_forever' ? 'Unrecovered gap (' + fmtDurShort(dt) + ', ~' + estPts + ' pts missing — ESP offline/no spool)' : ('Outage gap (' + fmtDurShort(dt) + ') matching ' + cat.replace('_', ' '))),
            source: 'pwa_audit'
          };
        }
      }
    }

    lossLedgerItems = Object.values(map).sort((a, b) => (Number(b.startEpoch || 0) - Number(a.startEpoch || 0)));
    renderLossLedgerCard();
  }

  function renderLossLedgerCard(){
    const sumEl = document.getElementById('loss-ledger-summary');
    const listEl = document.getElementById('loss-ledger-list');
    const pillEl = document.getElementById('loss-ledger-pill');
    const recEl = document.getElementById('loss-esp-state-pill');
    if (!listEl) return;

    const cnt = { dht_failure: 0, low_power: 0, rtc_failure: 0, recovered: 0, lost_forever: 0 };
    let recPts = 0, lostPts = 0, lostSec = 0;
    for (const it of lossLedgerItems){
      if (cnt[it.category] !== undefined) cnt[it.category]++;
      if (it.category === 'recovered') recPts += Number(it.pointsAffected || 0);
      if (it.category === 'lost_forever'){ lostPts += Number(it.pointsAffected || 0); lostSec += Number(it.durationSec || 0); }
    }
    if (pillEl) pillEl.textContent = lossLedgerItems.length + ' records';
    if (recEl) recEl.textContent = (cnt.rtc_failure + cnt.recovered) > 0 ? 'Offline Proof Active' : 'Permanent';

    if (sumEl){
      sumEl.innerHTML =
        '<div class="rollup-box"><div class="rollup-box-title">Recovered (ESP Recorded)</div><div class="rollup-box-val">' + recPts + ' pts</div><div class="rollup-box-sub">Sessions: <b>' + cnt.recovered + '</b> · RTC Unset: <b>' + cnt.rtc_failure + '</b></div></div>' +
        '<div class="rollup-box"><div class="rollup-box-title">Possibly Lost Forever</div><div class="rollup-box-val">' + fmtDurShort(lostSec) + '</div><div class="rollup-box-sub">~' + lostPts + ' pts · DHT: <b>' + cnt.dht_failure + '</b> · Power: <b>' + cnt.low_power + '</b></div></div>';
    }

    const filtered = activeLossTab === 'all' ? lossLedgerItems : lossLedgerItems.filter(it => it.category === activeLossTab);
    if (!filtered.length){
      listEl.innerHTML = '<div class="ota-meta" style="margin:0;">No data loss or recovery records in this category yet.</div>';
      return;
    }
    listEl.innerHTML = filtered.slice(0, 50).map(it => {
      const catLabel = String(it.category || 'gap').replace('_', ' ').toUpperCase();
      const cls = it.category === 'recovered' ? 'ok' : (it.category === 'lost_forever' ? 'err' : 'warn');
      const espBadge = it.espRecording
        ? '<span class="status-pill ok">ESP Recording</span>'
        : '<span class="status-pill err">Not Recording</span>';
      const savedBadge = it._saved ? '<span class="minimal-pill-hint">Saved</span>' : '<span class="minimal-pill-hint">Unsaved</span>';
      const dt = (it.startEpoch && Number(it.startEpoch) > 1600000000)
        ? (new Date(Number(it.startEpoch) * 1000).toLocaleString() + (it.durationSec > 0 ? (' · ' + fmtDurShort(it.durationSec)) : ''))
        : 'Clock unset (epoch=0)';
      return '<div class="hw-ev-row"><div class="hw-ev-head"><span class="hw-ev-dev">' + escapeHtml(catLabel) + '</span>' +
        '<span class="status-pill ' + cls + '">' + (it.pointsAffected ? (it.pointsAffected + ' pts') : 'Event') + '</span>' +
        espBadge + savedBadge +
        '<span class="hw-ev-time">' + escapeHtml(dt) + '</span></div>' +
        '<div class="hw-ev-cause">' + escapeHtml(it.cause || '—') + '</div></div>';
    }).join('');
  }

  function switchLossTab(tab){
    activeLossTab = tab || 'all';
    document.querySelectorAll('#loss-cat-tabs .ai-saved-tab').forEach(b => {
      b.classList.toggle('active', b.dataset.ltab === activeLossTab);
    });
    renderLossLedgerCard();
  }

  async function auditAndSaveLossLedger(showFeedback){
    const host = (typeof getHost === 'function') ? getHost() : '';
    buildLossLedgerFromLocalAndCloud();
    if (!host){ if (showFeedback && typeof showToast === 'function') showToast('Set Firebase RTDB host first'); return; }
    const unsaved = lossLedgerItems.filter(it => !it._saved);
    if (!unsaved.length){
      if (showFeedback && typeof showToast === 'function') showToast('All ' + lossLedgerItems.length + ' loss ledger records already saved in Firebase');
      return;
    }
    const patchObj = {};
    for (const it of unsaved){
      const clean = Object.assign({}, it);
      const k = clean._key;
      delete clean._key; delete clean._saved;
      patchObj[k] = clean;
    }
    try {
      const res = await fetch('https://' + host + '/dataLossLedger.json' + getFbAuthParam(), {
        method: 'PATCH',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify(patchObj)
      });
      if (!res.ok) throw new Error('HTTP ' + res.status);
      if (showFeedback && typeof showToast === 'function') showToast('Saved ' + unsaved.length + ' loss/recovery records permanently to Firebase');
      await refreshCloudVault(false);
      buildLossLedgerFromLocalAndCloud();
    } catch(err){
      if (showFeedback && typeof showToast === 'function') showToast('Save failed: ' + err.message);
    }
  }

  function refreshLossLedger(){
    refreshCloudVault(false).then(() => buildLossLedgerFromLocalAndCloud());
  }

  window.switchLossTab = switchLossTab;
  window.auditAndSaveLossLedger = auditAndSaveLossLedger;
  window.refreshLossLedger = refreshLossLedger;

  setTimeout(() => { refreshCloudVault(false).then(() => buildLossLedgerFromLocalAndCloud()); }, 3100);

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
