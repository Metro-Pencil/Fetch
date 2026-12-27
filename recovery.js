/* VERSION RULE: Bump the app version by +1 (e.g. 4.0.1 -> 4.0.2 across app-version.json, ui.js, index.html, sw.js, build.gradle.kts) on EVERY edit, even a single line or word change. */
// Room Logger — Hardware Faults Timeline & Un-Indexed Data Time-Placement Engine (v3.23.0)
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

  const LOG_RETENTION_SEC = 7 * 86400;
  let hwEventsSummary = { totalArchived: 0, faultCount: 0, totalDowntimeSec: 0, byCause: { brownout: 0, watchdog: 0, ota: 0, powerOn: 0, panic: 0, dht22: 0, rtc: 0, other: 0 }, lastPrunedAt: 0 };
  let dataLossSummary = { archivedRecords: 0, cnt: { dht_failure: 0, low_power: 0, rtc_failure: 0, recovered: 0, lost_forever: 0 }, lostSec: 0, pwrSec: 0, dhtSec: 0, unkSec: 0, recoveredPts: 0, lastPrunedAt: 0 };

  function classifyHwCause(e){
    const dev = String(e.device || '').toLowerCase();
    const c = String(e.cause || '').toLowerCase();
    if (dev === 'dht22' || c.includes('dht')) return 'dht22';
    if (dev === 'rtc' || c.includes('rtc')) return 'rtc';
    if (c.includes('brownout')) return 'brownout';
    if (c.includes('watchdog')) return 'watchdog';
    if (c.includes('ota') || c.includes('software')) return 'ota';
    if (c.includes('panic') || c.includes('crash')) return 'panic';
    if (c.includes('power-on') || c.includes('power on')) return 'powerOn';
    return 'other';
  }

  async function fetchHwEvents(){
    const host = (typeof getHost === 'function') ? getHost() : '';
    if (!host) return window.hwEventsList;
    const [data, sumData] = await Promise.all([
      fetchJsonFast(appendAuthParam('https://' + host + '/hwEvents.json'), 4500),
      fetchJsonFast(appendAuthParam('https://' + host + '/hwEventsSummary.json'), 4500)
    ]);
    if (sumData && typeof sumData === 'object'){
      hwEventsSummary = Object.assign({ totalArchived: 0, faultCount: 0, totalDowntimeSec: 0, byCause: { brownout: 0, watchdog: 0, ota: 0, powerOn: 0, panic: 0, dht22: 0, rtc: 0, other: 0 }, lastPrunedAt: 0 }, sumData);
      hwEventsSummary.byCause = Object.assign({ brownout: 0, watchdog: 0, ota: 0, powerOn: 0, panic: 0, dht22: 0, rtc: 0, other: 0 }, sumData.byCause || {});
    }
    if (data !== null){
      const all = normalizeHwEvents(data);
      const cutoffSec = Math.floor(Date.now() / 1000) - LOG_RETENTION_SEC;
      const keep = [];
      const expired = [];
      for (const e of all){
        const ep = Number(e.epoch || 0);
        if (ep > 1600000000 && ep < cutoffSec && e._fbKey){
          expired.push(e);
        } else {
          keep.push(e);
        }
      }
      if (expired.length){
        for (const e of expired){
          hwEventsSummary.totalArchived = (Number(hwEventsSummary.totalArchived) || 0) + 1;
          if (e.state === 'down') hwEventsSummary.faultCount = (Number(hwEventsSummary.faultCount) || 0) + 1;
          hwEventsSummary.totalDowntimeSec = (Number(hwEventsSummary.totalDowntimeSec) || 0) + Math.max(0, Number(e.downtimeSec || 0));
          const bucket = classifyHwCause(e);
          hwEventsSummary.byCause[bucket] = (Number(hwEventsSummary.byCause[bucket]) || 0) + 1;
        }
        hwEventsSummary.lastPrunedAt = Math.floor(Date.now() / 1000);
        try {
          const sRes = await fetch(appendAuthParam('https://' + host + '/hwEventsSummary.json'), {
            method: 'PUT',
            headers: { 'Content-Type': 'application/json' },
            body: JSON.stringify(hwEventsSummary)
          });
          if (sRes.ok){
            const delPatch = {};
            for (const e of expired) delPatch[e._fbKey] = null;
            await fetch(appendAuthParam('https://' + host + '/hwEvents.json'), {
              method: 'PATCH',
              headers: { 'Content-Type': 'application/json' },
              body: JSON.stringify(delPatch)
            }).catch(() => {});
          }
        } catch(e){}
      }
      window.hwEventsList = keep;
      try { localStorage.setItem(HW_EVENTS_LS, JSON.stringify(window.hwEventsList)); } catch(e) {}
      renderHwEventsCard();
      if (typeof chartTemp !== 'undefined' && chartTemp) chartTemp.update('none');
      if (typeof chartHum !== 'undefined' && chartHum) chartHum.update('none');
    }
    return window.hwEventsList;
  }

  function renderHwEventsCard(){
    const listEl = document.getElementById('hw-events-list');
    const pillEl = document.getElementById('hw-events-pill');
    const evs = window.hwEventsList || [];
    const archN = Number(hwEventsSummary && hwEventsSummary.totalArchived) || 0;
    if (pillEl){
      const faults = evs.filter(e => e.state === 'down').length + (Number(hwEventsSummary && hwEventsSummary.faultCount) || 0);
      pillEl.textContent = faults > 0
        ? (faults + ' fault' + (faults === 1 ? '' : 's') + ' · 7d raw')
        : ((evs.length || archN) ? 'All healthy · 7d raw' : 'No faults');
    }
    if (!listEl) return;
    let archBanner = '';
    if (archN > 0){
      const bc = hwEventsSummary.byCause || {};
      const parts = [];
      if (bc.brownout) parts.push('Brownouts: <b>' + bc.brownout + '</b>');
      if (bc.watchdog) parts.push('Watchdog: <b>' + bc.watchdog + '</b>');
      if (bc.ota) parts.push('OTA: <b>' + bc.ota + '</b>');
      if (bc.dht22) parts.push('DHT22: <b>' + bc.dht22 + '</b>');
      if (bc.rtc) parts.push('RTC: <b>' + bc.rtc + '</b>');
      if (bc.panic) parts.push('Panic: <b>' + bc.panic + '</b>');
      archBanner = '<div class="ota-meta" style="margin:0 0 8px;padding:7px 10px;border-radius:8px;background:var(--panel-2);border:1px solid var(--border);">' +
        '<b>Lifetime Archived (&gt;7d pruned):</b> ' + archN + ' events' +
        (parts.length ? (' · ' + parts.join(' · ')) : '') +
        (hwEventsSummary.totalDowntimeSec > 0 ? (' · Down: <b>' + fmtDurShort(hwEventsSummary.totalDowntimeSec) + '</b>') : '') +
        '</div>';
    }
    if (!evs.length){
      listEl.innerHTML = archBanner + '<div class="ota-meta" style="margin:0;">No hardware events in the last 7 days.</div>';
      return;
    }
    listEl.innerHTML = archBanner + evs.slice(0, 25).map(e => {
      const dev = String(e.device || 'hw').toUpperCase();
      const isDown = e.state === 'down';
      const badgeCls = isDown ? 'err' : (dev === 'BOOT' ? 'warn' : 'ok');
      const stateTxt = isDown ? 'REAL FAULT' : (dev === 'BOOT' ? 'REAL BOOT' : 'RECOVERED');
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
    // Merge ESP32 24h UTC template shifted into local hour bins if any hour bin is empty
    if (espUnindexedTemplate && Array.isArray(espUnindexedTemplate.hourlyTemplate24h)){
      const tzShiftHr = Math.round(-new Date().getTimezoneOffset() / 60);
      for (const p of espUnindexedTemplate.hourlyTemplate24h){
        if (!p || typeof p.hr !== 'number') continue;
        const localHr = ((p.hr + tzShiftHr) % 24 + 24) % 24;
        if (tpl[localHr] === null){
          tpl[localHr] = { hr: localHr, mT: p.t, sT: 1.5, mH: p.h, sH: 5.0, slopeT: 0, slopeH: 0 };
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
      const timeFitPct = Math.round(Math.max(20, Math.min(95, (0.50 * fitScore + 0.30 * diurnalScore + 0.20 * slopeScore) * 100)));
      const contPct = Math.round(boundaryScore * 100);
      const hwPct = 55;
      const accPct = Math.round((0.40 * timeFitPct + 0.35 * contPct + 0.25 * hwPct) * 10) / 10;
      return {
        startEpoch: Math.round(t0),
        endEpoch: Math.round(tEnd),
        firstRel,
        rawScore: total,
        confidencePct: Math.round(Math.max(5, Math.min(99, total * 100))),
        accuracyPct: accPct,
        timeFitPct,
        continuityPct: contPct,
        hwChainPct: hwPct,
        methodLabel: 'Diurnal/Slope Solver',
        boundaryPct: contPct,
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
      const exactEnd = Math.round(Number(session.exactBootEpoch) + lastRel);
      top.push({
        startEpoch: exactStart,
        endEpoch: exactEnd,
        firstRel,
        rawScore: 1.0,
        confidencePct: 100,
        accuracyPct: 100.0,
        timeFitPct: 100,
        continuityPct: 100,
        hwChainPct: 100,
        methodLabel: 'Exact RTC/NTP Lock',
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

  // Exact-Anchor + Proportional bootSeq Chain + hwEvents Corroboration Solver (v3.23.0)
  // Translates human/first-principles outage analysis into deterministic placement + real accuracyPct scoring.
  function seamContinuityScore(tA, hA, tB, hB){
    if (!Number.isFinite(tA) || !Number.isFinite(hA) || !Number.isFinite(tB) || !Number.isFinite(hB)) return null;
    const dT = Math.abs(tB - tA);
    const dH = Math.abs(hB - hA);
    return Math.max(0, Math.min(100, 100 - (25 * dT + 4 * dH)));
  }

  function solveAnchoredBootSeqChain(sessionsOrdered, validReadings, hwEvents){
    if (!sessionsOrdered || !sessionsOrdered.length) return null;
    const indexed = (validReadings || []).map(r => ({
      ep: Math.round(r.epochMs / 1000),
      t: r.temp !== undefined ? r.temp : r.t,
      h: r.hum !== undefined ? r.hum : r.h
    })).filter(r => r.ep > 1600000000 && Number.isFinite(r.t) && Number.isFinite(r.h))
      .sort((a, b) => a.ep - b.ep);

    const ordered = sessionsOrdered.slice().sort((a, b) => {
      const sa = Number(a.bootSeq || 0), sb = Number(b.bootSeq || 0);
      if (sa > 0 && sb > 0 && sa !== sb) return sa - sb;
      const fa = (a.flushIndex !== undefined && a.flushIndex >= 0) ? Number(a.flushIndex) : 1e9;
      const fb = (b.flushIndex !== undefined && b.flushIndex >= 0) ? Number(b.flushIndex) : 1e9;
      if (fa !== fb) return fa - fb;
      return String(a.bootId || '').localeCompare(String(b.bootId || ''));
    });
    const upperEnd = Math.max(...ordered.map(s => Number(s.uploadEpoch || 0))) || Math.floor(Date.now() / 1000);
    const validLower = ordered.map(s => Number(s.lastKnownEpoch || 0)).filter(x => x > 1600000000);
    const lowerStart = validLower.length ? Math.min(...validLower) : (upperEnd - 7 * 86400);

    // Find the main indexed gap covering [lowerStart, upperEnd]
    const inWin = indexed.filter(r => r.ep >= lowerStart - 3600 && r.ep <= upperEnd + 3600);
    let gStart = lowerStart, gEnd = upperEnd, gBefore = null, gAfter = null;
    if (inWin.length){
      let bestDur = -1;
      const tryGap = (s, e, b, a) => {
        if (e - s > bestDur){ bestDur = e - s; gStart = s; gEnd = e; gBefore = b; gAfter = a; }
      };
      if (inWin[0].ep - lowerStart > 60) tryGap(lowerStart, inWin[0].ep, null, inWin[0]);
      for (let i = 0; i < inWin.length - 1; i++) tryGap(inWin[i].ep, inWin[i + 1].ep, inWin[i], inWin[i + 1]);
      const tail = inWin[inWin.length - 1];
      if (upperEnd - tail.ep > 60) tryGap(tail.ep, upperEnd, tail, null);
    }

    // Build hwEvents lookup by bootId for hardware-chain corroboration
    const hwByBoot = {};
    for (const ev of (hwEvents || [])){
      if (ev && ev.bootId){
        if (!hwByBoot[ev.bootId]) hwByBoot[ev.bootId] = [];
        hwByBoot[ev.bootId].push(ev);
      }
    }

    const items = ordered.map(sess => {
      const pts = (sess.points || []).slice().sort((a, b) => a.relSec - b.relSec);
      const firstRel = pts[0].relSec;
      const lastRel = pts[pts.length - 1].relSec;
      const exactBoot = (sess.exactBootEpoch && Number(sess.exactBootEpoch) > 1600000000) ? Number(sess.exactBootEpoch) : 0;
      return {
        sess,
        pts,
        firstRel,
        lastRel,
        exactBoot,
        bootSeq: Number(sess.bootSeq || 0),
        firstPt: pts[0],
        lastPt: pts[pts.length - 1],
        bootEpoch: exactBoot,
        startEpoch: exactBoot ? Math.round(exactBoot + firstRel) : 0,
        endEpoch: exactBoot ? Math.round(exactBoot + lastRel) : 0,
        segAvailSec: 0,
        segSlackSec: 0,
        segTotalSteps: 1,
        minDistSteps: 0
      };
    });

    // Partition unanchored items into contiguous segments bounded by left/right anchors
    let idx = 0;
    while (idx < items.length){
      if (items[idx].exactBoot > 0){ idx++; continue; }
      const segStart = idx;
      while (idx < items.length && items[idx].exactBoot === 0) idx++;
      const segEnd = idx; // exclusive
      const seg = items.slice(segStart, segEnd);

      const leftAnchor = segStart > 0 ? items[segStart - 1] : null;
      const rightAnchor = segEnd < items.length ? items[segEnd] : null;

      const leftEp = leftAnchor ? leftAnchor.endEpoch : gStart;
      const rightEp = rightAnchor ? rightAnchor.exactBoot : gEnd;
      const availSec = rightEp - leftEp;
      const recordedUptimeSum = seg.reduce((acc, it) => acc + Math.max(1, it.lastRel), 0);
      const slackSec = availSec - recordedUptimeSum;
      if (availSec <= 0 || slackSec < -60) return null; // Doesn't fit cleanly; let DP handle edge case

      const clampedSlack = Math.max(0, slackSec);
      const hasSeqs = seg.every(it => it.bootSeq > 0);
      let stepDeltas = [];
      let trailingSteps = 1;
      if (hasSeqs){
        const leftSeq = leftAnchor && leftAnchor.bootSeq > 0 ? leftAnchor.bootSeq : (seg[0].bootSeq - 1);
        // Compress brownout-storm bootSeq jumps with sqrt/cap so 15 rapid brownout resets in 20s don't steal all outage slack
        const softStep = (d) => Math.min(3.5, Math.max(1, 1 + Math.log2(Math.max(1, d))));
        for (let k = 0; k < seg.length; k++){
          const prevSeq = k === 0 ? leftSeq : seg[k - 1].bootSeq;
          stepDeltas.push(softStep(Math.max(1, seg[k].bootSeq - prevSeq)));
        }
        trailingSteps = (rightAnchor && rightAnchor.bootSeq > 0)
          ? softStep(Math.max(1, rightAnchor.bootSeq - seg[seg.length - 1].bootSeq))
          : 1;
      } else {
        stepDeltas = seg.map(() => 1);
        trailingSteps = 1;
      }
      const totalSteps = stepDeltas.reduce((a, b) => a + b, 0) + trailingSteps;
      const secPerStep = clampedSlack / Math.max(1, totalSteps);

      let currEp = leftEp;
      let cumSteps = 0;
      for (let k = 0; k < seg.length; k++){
        cumSteps += stepDeltas[k];
        const bootEp = currEp + stepDeltas[k] * secPerStep;
        seg[k].bootEpoch = bootEp;
        seg[k].startEpoch = Math.round(bootEp + seg[k].firstRel);
        seg[k].endEpoch = Math.round(bootEp + seg[k].lastRel);
        seg[k].segAvailSec = availSec;
        seg[k].segSlackSec = clampedSlack;
        seg[k].segTotalSteps = totalSteps;
        seg[k].minDistSteps = Math.min(cumSteps, totalSteps - cumSteps);
        currEp = bootEp + seg[k].lastRel;
      }
    }

    // Score every placed session using real Time-Window Fit (40%) + Boundary Continuity (35%) + HW-Chain Proof (25%)
    const out = {};
    for (let i = 0; i < items.length; i++){
      const it = items[i];
      if (it.exactBoot > 0){
        out[it.sess.bootId] = {
          startEpoch: it.startEpoch,
          endEpoch: it.endEpoch,
          firstRel: it.firstRel,
          confidencePct: 100,
          accuracyPct: 100.0,
          timeFitPct: 100,
          continuityPct: 100,
          hwChainPct: 100,
          methodLabel: 'Exact RTC/NTP Lock',
          boundaryPct: 100,
          slopePct: 100,
          diurnalPct: 100,
          exactSameBoot: true,
          chainSolved: true,
          chainSize: items.length,
          bootSeq: it.bootSeq,
          gapStart: gStart,
          gapEnd: gEnd
        };
        continue;
      }

      // 1. Time-Window Fit (40%)
      const slackRatio = Math.min(1, it.segSlackSec / Math.max(60, it.segAvailSec));
      const distFrac = it.minDistSteps / Math.max(1, it.segTotalSteps);
      const estUncertaintySec = Math.min(it.segSlackSec * 0.65, it.segSlackSec * (0.15 + 0.75 * distFrac));
      const timeFitPct = Math.round(Math.max(45, Math.min(97, 98 - (estUncertaintySec / 10) - (slackRatio * 35))));

      // 2. Boundary Continuity (35%) — compare entry & exit against actual neighbors
      const leftNeighbor = i > 0 ? items[i - 1].lastPt : (gBefore ? { t: gBefore.t, h: gBefore.h } : null);
      const rightNeighbor = i < items.length - 1 ? items[i + 1].firstPt : (gAfter ? { t: gAfter.t, h: gAfter.h } : null);
      const seams = [];
      if (leftNeighbor){
        const sc = seamContinuityScore(leftNeighbor.t, leftNeighbor.h, it.firstPt.t, it.firstPt.h);
        if (sc !== null) seams.push(sc);
      }
      if (rightNeighbor){
        const sc = seamContinuityScore(it.lastPt.t, it.lastPt.h, rightNeighbor.t, rightNeighbor.h);
        if (sc !== null) seams.push(sc);
      }
      const continuityPct = seams.length ? Math.round(seams.reduce((a, b) => a + b, 0) / seams.length) : 80;

      // 3. HW-Chain Proof (25%)
      const hasDirectHw = Boolean(hwByBoot[it.sess.bootId] && hwByBoot[it.sess.bootId].length);
      const hasPrevHw = Boolean(it.sess.prevBootId && hwByBoot[it.sess.prevBootId] && hwByBoot[it.sess.prevBootId].length);
      const nearExactAnchor = (i + 1 < items.length && items[i + 1].exactBoot > 0 && Math.abs(items[i + 1].bootSeq - it.bootSeq) <= 4) ||
                              (i > 0 && items[i - 1].exactBoot > 0 && Math.abs(it.bootSeq - items[i - 1].bootSeq) <= 4);
      let hwChainPct = 85;
      if (hasDirectHw || nearExactAnchor) hwChainPct = 100;
      else if (hasPrevHw || it.pts.length >= 5) hwChainPct = 90;

      const accuracyPct = Math.round((0.40 * timeFitPct + 0.35 * continuityPct + 0.25 * hwChainPct) * 10) / 10;

      out[it.sess.bootId] = {
        startEpoch: it.startEpoch,
        endEpoch: it.endEpoch,
        firstRel: it.firstRel,
        confidencePct: Math.round(accuracyPct),
        accuracyPct,
        timeFitPct,
        continuityPct,
        hwChainPct,
        methodLabel: 'Proportional bootSeq Chain',
        boundaryPct: continuityPct,
        slopePct: timeFitPct,
        diurnalPct: hwChainPct,
        chainSolved: true,
        chainSize: items.length,
        bootSeq: it.bootSeq,
        gapStart: gStart,
        gapEnd: gEnd
      };
    }
    return out;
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
    const fullPaths = dp.filter(d => d && Array.isArray(d.path) && d.path.length === K);
    const pool = fullPaths.length ? fullPaths : dp;
    pool.sort((a, b) => b.score - a.score);
    const bestStarts = (pool[0] && Array.isArray(pool[0].path)) ? pool[0].path : [];
    const out = {};
    bestStarts.forEach((t0, i) => {
      if (!meta[i]) return;
      const m = meta[i];
      const dpConf = Math.round(Math.min(90, 70 + (K >= 8 ? 12 : 8)));
      out[m.sess.bootId] = {
        startEpoch: Math.round(t0),
        endEpoch: Math.round(t0 + m.spanSec),
        firstRel: m.firstRel,
        confidencePct: dpConf,
        accuracyPct: dpConf,
        timeFitPct: dpConf,
        continuityPct: 84,
        hwChainPct: 80,
        methodLabel: 'Multi-Boot DP Chain',
        boundaryPct: 84,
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
            flushIndex: (val.flushIndex !== undefined && val.flushIndex !== null) ? Number(val.flushIndex) : -1,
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
          if (val.flushIndex !== undefined && val.flushIndex !== null && (merged[bid].flushIndex < 0 || Number(val.flushIndex) < merged[bid].flushIndex)) merged[bid].flushIndex = Number(val.flushIndex);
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
      const batchBtn = document.getElementById('btn-approve-high-acc');
      if (batchBtn) batchBtn.style.display = 'none';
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
    const orderedBoots = keys.map(k => unindexedSessions[k])
      .filter(s => Number(s.bootSeq || 0) > 0 || (s.flushIndex !== undefined && s.flushIndex >= 0))
      .sort((a, b) => {
        const sa = Number(a.bootSeq || 0), sb = Number(b.bootSeq || 0);
        if (sa > 0 && sb > 0 && sa !== sb) return sa - sb;
        return Number(a.flushIndex ?? 1e9) - Number(b.flushIndex ?? 1e9);
      });
    if (orderedBoots.length >= 2){
      // Cluster sessions belonging to the same outage window (by uploadEpoch proximity <= 2h or overlapping [lastKnown, upload])
      const clusters = [];
      for (const s of orderedBoots){
        const up = Number(s.uploadEpoch || 0);
        const lk = Number(s.lastKnownEpoch || 0);
        let placed = false;
        for (const cl of clusters){
          const refUp = Number(cl[cl.length - 1].uploadEpoch || 0);
          const refLk = Number(cl[0].lastKnownEpoch || 0);
          if ((up > 0 && refUp > 0 && Math.abs(up - refUp) <= 7200) || (lk > 1600000000 && refLk > 1600000000 && Math.abs(lk - refLk) <= 1800)){
            cl.push(s);
            placed = true;
            break;
          }
        }
        if (!placed) clusters.push([s]);
      }
      for (const grp of clusters){
        if (grp.length >= 2){
          const solved = solveAnchoredBootSeqChain(grp, validReadings, window.hwEventsList || []) || solveUnindexedChain(grp, validReadings);
          if (solved) Object.assign(chainMap, solved);
        }
      }
    }

    // Sort display order chronologically by bootSeq / flushIndex so the user sees the outage in true order
    const sortedKeys = keys.slice().sort((a, b) => {
      const sa = Number(unindexedSessions[a].bootSeq || 0), sb = Number(unindexedSessions[b].bootSeq || 0);
      if (sa > 0 && sb > 0 && sa !== sb) return sa - sb;
      return Number(unindexedSessions[a].flushIndex ?? 1e9) - Number(unindexedSessions[b].flushIndex ?? 1e9);
    });
    let highAccCount = 0;

    const espPend = Number(window._espPendingQueueCount || 0);
    const drainWarnHtml = espPend > 0
      ? '<div class="unidx-card" style="border-color:var(--warn,#f59e0b);background:rgba(245,158,11,0.08);margin-bottom:10px;">' +
        '<div class="hw-ev-head"><span class="hw-ev-dev">⏳ Indexed Queue Still Uploading</span><span class="status-pill warn">' + espPend + ' rows left</span></div>' +
        '<div class="ota-meta" style="margin:4px 0 0;">ESP32 is still flushing real timestamped readings to Firebase. Wait until the offline queue hits <b>0</b> (then Refresh) before approving placements so backward &amp; forward anchors are complete.</div></div>'
      : '';
    listEl.innerHTML = drainWarnHtml + sortedKeys.map(bootId => {
      const s = unindexedSessions[bootId];
      const pts = s.points || [];
      const spanMin = pts.length >= 2 ? Math.max(1, Math.round((pts[pts.length - 1].relSec - pts[0].relSec) / 60)) : 1;
      let basePreds = solveUnindexedSession(s, validReadings);
      const chainPred = chainMap[bootId] || null;
      const preds = [];
      // Hard rule: when a session is solved as part of an ordered non-overlapping bootSeq chain,
      // the chain placement is ALWAYS #1 — single-boot guesses can NEVER override it or break chronology.
      if (chainPred){
        preds.push(chainPred);
      }
      const sortedBase = basePreds.slice().sort((a, b) =>
        (Number(b.exactSameBoot ? 1 : 0) - Number(a.exactSameBoot ? 1 : 0)) ||
        (Number(b.accuracyPct ?? b.confidencePct ?? 0) - Number(a.accuracyPct ?? a.confidencePct ?? 0))
      );
      for (const c of sortedBase){
        // If chain exists, never promote a single-boot candidate that overlaps another chain boot's slot
        if (chainPred){
          const overlapsSibling = Object.entries(chainMap).some(([obid, op]) =>
            obid !== bootId && c.startEpoch < op.endEpoch && c.endEpoch > op.startEpoch
          );
          if (overlapsSibling) continue;
        }
        if (preds.every(p => Math.abs(p.startEpoch - c.startEpoch) >= 90)){
          preds.push(c);
          if (preds.length >= 3) break;
        }
      }
      unindexedPredictions[bootId] = preds;
      const bestAcc = preds[0] ? Number(preds[0].accuracyPct ?? preds[0].confidencePct ?? 0) : 0;
      if (bestAcc >= 90) highAccCount++;

      const candHtml = preds.map((c, idx) => {
        const startStr = new Date(c.startEpoch * 1000).toLocaleString();
        const endStr = new Date(c.endEpoch * 1000).toLocaleTimeString();
        const acc = Number(c.accuracyPct ?? c.confidencePct ?? 0);
        const accStr = (acc % 1 === 0) ? (acc.toFixed(0) + '%') : (acc.toFixed(1) + '%');
        const accCls = acc >= 90 ? 'ok' : (acc >= 75 ? 'warn' : 'err');
        const accVerdict = c.exactSameBoot ? 'Exact Lock' : (acc >= 90 ? 'High · Safe to Add' : (acc >= 75 ? 'Moderate · Review' : 'Low · Check'));
        const methodTxt = c.methodLabel || (c.exactSameBoot ? 'Exact RTC/NTP Lock' : 'Diurnal/Slope Solver');
        const subMeta = (c.timeFitPct !== undefined)
          ? ('Time Fit ' + c.timeFitPct + '% · Continuity ' + c.continuityPct + '% · HW Chain ' + c.hwChainPct + '% · ' + methodTxt)
          : ('Boundary ' + c.boundaryPct + '% · Slope ' + c.slopePct + '% · Diurnal ' + c.diurnalPct + '%');
        return '<div class="unidx-cand">' +
          '<div><b>#' + (idx + 1) + '</b> <span class="status-pill ' + accCls + '" style="margin-right:4px;">Accuracy ' + accStr + ' · ' + accVerdict + '</span> ' + escapeHtml(startStr + ' → ' + endStr) +
          '<div class="ota-meta" style="margin:2px 0 0;">' + escapeHtml(subMeta) + '</div></div>' +
          '<button type="button" class="btn-primary" style="min-height:30px;padding:4px 10px;font-size:11px;" data-job-key="apv-' + escapeHtml(bootId) + '-' + idx + '" onclick="runBtnJob(this,\'apv-' + escapeHtml(bootId) + '-' + idx + '\',() => approveUnindexedPlacement(\'' + escapeHtml(bootId) + '\',' + c.startEpoch + '),\'Placing…\',\'Placed\')">Approve &amp; Place</button>' +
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
          '<button type="button" class="btn-ghost" data-job-key="ai-' + escapeHtml(bootId) + '" onclick="runBtnJob(this,\'ai-' + escapeHtml(bootId) + '\',() => askGeminiForUnindexed(\'' + escapeHtml(bootId) + '\'),\'Asking AI…\',\'AI Replied\')">Ask Gemini AI</button>' +
          '<button type="button" class="btn-ghost" data-job-key="dsc-' + escapeHtml(bootId) + '" onclick="runBtnJob(this,\'dsc-' + escapeHtml(bootId) + '\',() => discardUnindexedSession(\'' + escapeHtml(bootId) + '\'),\'Discarding…\',\'Discarded\')">Discard</button>' +
        '</div>' +
        '<div class="ota-meta" id="unidx-ai-' + escapeHtml(bootId) + '" style="margin-top:6px;"></div>' +
      '</div>';
    }).join('');
    const batchBtn = document.getElementById('btn-approve-high-acc');
    if (batchBtn){
      if (window.syncBtnSpinners) window.syncBtnSpinners();
      if (highAccCount > 0 && espPend === 0){
        batchBtn.style.display = '';
        batchBtn.textContent = 'Approve All ≥90% (' + highAccCount + ')';
      } else {
        batchBtn.style.display = 'none';
      }
    }
  }

  async function approveUnindexedPlacement(bootId, startEpochSec, silent){
    const s = unindexedSessions[bootId];
    const host = (typeof getHost === 'function') ? getHost() : '';
    if (!s || !host || !startEpochSec) return false;
    const pts = (s.points || []).slice().sort((a, b) => a.relSec - b.relSec);
    if (!pts.length) return false;
    const firstRel = pts[0].relSec;
    const lastRel = pts[pts.length - 1].relSec;
    const proposedStart = Math.round(Number(startEpochSec));
    const proposedEnd = Math.round(proposedStart + Math.max(0, lastRel - firstRel));
    if (!silent && typeof getValidSorted === 'function'){
      const existing = getValidSorted();
      const hits = existing.filter(r => {
        const ep = Math.round(r.epochMs / 1000);
        return ep >= proposedStart && ep <= proposedEnd;
      });
      if (hits.length >= 2){
        if (!confirm('Warning: This placement overlaps ' + hits.length + ' existing reading(s) in Firebase (' + new Date(proposedStart * 1000).toLocaleTimeString() + ' – ' + new Date(proposedEnd * 1000).toLocaleTimeString() + '). Place anyway?')) return false;
      }
    }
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
      // Permanently log recovery in Firebase /dataLossLedger
      const startEp = Math.round(Number(startEpochSec));
      const endEp = Math.round(startEp + Math.max(0, lastRel - firstRel));
      const ledgerRec = {};
      ledgerRec['dl_rec_' + bootId] = {
        category: 'recovered',
        startEpoch: startEp,
        endEpoch: endEp,
        durationSec: Math.max(60, endEp - startEp),
        espRecording: true,
        pointsAffected: pts.length,
        bootId: bootId,
        cause: 'Recovered ' + pts.length + ' offline readings from boot ' + bootId + ' into Firebase',
        source: 'pwa_recovery'
      };
      fetch('https://' + host + '/dataLossLedger.json' + getFbAuthParam(), {
        method: 'PATCH',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify(ledgerRec)
      }).catch(() => {});

      delete unindexedSessions[bootId];
      if (!silent){
        renderUnindexedRecoveryCard();
        showToast('Placed ' + pts.length + ' recovered readings into Firebase!');
        if (typeof fetchReadings === 'function') fetchReadings();
        refreshCloudVault(false).then(() => buildLossLedgerFromLocalAndCloud());
      }
      return true;
    } catch(err) {
      if (!silent) showToast('Placement failed: ' + err.message);
      return false;
    }
  }

  async function approveAllHighAccuracyUnindexed(minAcc){
    const thresh = Number(minAcc || 90);
    const targets = Object.keys(unindexedSessions || {}).filter(bid => {
      const preds = unindexedPredictions[bid] || [];
      return preds.length && Number(preds[0].accuracyPct ?? preds[0].confidencePct ?? 0) >= thresh;
    }).sort((a, b) => Number(unindexedSessions[a].bootSeq || 0) - Number(unindexedSessions[b].bootSeq || 0));
    if (!targets.length){
      showToast('No sessions meet the ≥' + thresh + '% accuracy threshold');
      return;
    }
    const totalPts = targets.reduce((acc, bid) => acc + ((unindexedSessions[bid].points || []).length), 0);
    if (!confirm('Place ' + targets.length + ' high-accuracy session(s) (' + totalPts + ' readings, all ≥' + thresh + '% accuracy) into Firebase?')) return;
    let placed = 0;
    for (const bid of targets){
      const best = unindexedPredictions[bid][0];
      const ok = await approveUnindexedPlacement(bid, best.startEpoch, true);
      if (ok) placed++;
    }
    renderUnindexedRecoveryCard();
    showToast('Placed ' + placed + '/' + targets.length + ' high-accuracy sessions (' + totalPts + ' readings)!');
    if (typeof fetchReadings === 'function') fetchReadings();
    refreshCloudVault(false).then(() => buildLossLedgerFromLocalAndCloud());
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

  async function triggerEspUnindexedMatch(){
    if (typeof sendCloudCommand !== 'function'){ showToast('Cloud queue unavailable'); return; }
    await sendCloudCommand({ action: 'matchUnindexed' }, 'Running un-indexed time-match baseline on ESP32…', 'home-actions');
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
      const modelId = (typeof getCachedGeminiModel === 'function' && getCachedGeminiModel()) || 'gemini-2.5-flash-lite';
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
      const [status, hwEvents, analytics, rollup, hourly48h, perfStats, procTimings, unindexed, lossLedger, chaosMetrics, c3Status, briefHistory] = await Promise.all([
        grab('/status.json'),
        grab('/hwEvents.json'),
        grab('/analytics.json'),
        grab('/climateRollup.json'),
        grab('/hourly48h.json'),
        grab('/perfStats.json'),
        grab('/processTimings.json'),
        grab('/unindexed.json'),
        grab('/dataLossLedger.json'),
        grab('/chaosLab/metrics.json'),
        grab('/c3Status.json'),
        grab('/dailyBriefHistory.json')
      ]);
      const report = {
        exportedAt: new Date().toISOString(),
        appVersion: (typeof APP_VERSION !== 'undefined') ? APP_VERSION : '3.30.1',
        firebaseHost: host || null,
        status: status || (typeof lastFetchedStatus !== 'undefined' ? lastFetchedStatus : null),
        c3Status: c3Status || null,
        hwEvents: hwEvents || window.hwEventsList || [],
        unindexedSessions: unindexed || unindexedSessions || {},
        unindexedPredictions: unindexedPredictions || {},
        dataLossLedger: lossLedger || lossLedgerItems || [],
        chaosMetrics: chaosMetrics || null,
        dailyBriefHistory: briefHistory || [],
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
      setTimeout(() => URL.revokeObjectURL(url), 8000);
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
    const oldCmdQ   = vaultCache.cmdQEntries.filter(([, v]) => { const ts = v && Number(v.createdAt || v.ts || 0); return ts > 0 && ts < cutoffMs; });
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
        const keyedOld = del.oldEvents.filter(e => e._fbKey && !e._isLegacyArr);
        if (keyedOld.length === del.oldEvents.length) {
          const results = await Promise.all(keyedOld.map(e =>
            fetch('https://' + host + '/hwEvents/' + encodeURIComponent(e._fbKey) + '.json' + getFbAuthParam(), { method: 'DELETE' })
          ));
          if (results.some(r => !r.ok)) throw new Error('Some fault event deletes failed');
        } else {
          const keep = vaultCache.hwEvents.filter(e => !del.oldEvents.includes(e));
          const obj = {};
          keep.forEach((e, idx) => {
            const clean = Object.assign({}, e);
            const key = (clean._fbKey && !clean._isLegacyArr) ? clean._fbKey : ('e_' + (clean.epoch || 0) + '_' + (clean.bootId || 'k') + '_' + idx);
            delete clean._fbKey; delete clean._isLegacyArr;
            obj[key] = clean;
          });
          const res = await fetch('https://' + host + '/hwEvents.json' + getFbAuthParam(), {
            method: 'PUT', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify(obj)
          });
          if (!res.ok) throw new Error('HTTP ' + res.status);
        }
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
      setTimeout(() => URL.revokeObjectURL(url), 15000);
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
        // On DHT22 'up' recovery events, ep is the END of the outage, so startEpoch = ep - downSec
        const sEp = (downSec > 0 && ep > downSec) ? (ep - downSec) : ep;
        const eEp = ep;
        // Skip if ESP32 already logged an overlapping dht_failure entry for the same outage
        const alreadyLogged = Object.values(map).some(x => x.category === 'dht_failure' && x.source === 'esp32' && Number(x.durationSec || 0) > 0 && Math.abs(Number(x.endEpoch || 0) - eEp) <= 120);
        const key = 'dl_dht_' + sEp + '_' + (e.bootId || 'x');
        if (!alreadyLogged && (!map[key] || (downSec > 0 && Number(map[key].durationSec || 0) === 0))){
          map[key] = {
            _key: key, _saved: map[key] ? map[key]._saved : false,
            category: 'dht_failure', startEpoch: sEp, endEpoch: eEp, durationSec: downSec,
            espRecording: false, pointsAffected: Math.max(downSec > 0 ? 1 : 0, Math.round(downSec / 60)),
            bootId: e.bootId || '', cause: cause || 'DHT22 sensor read timeout', source: 'pwa_audit'
          };
        }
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
    const recCutoffSec = Math.floor(Date.now() / 1000) - LOG_RETENTION_SEC;
    for (const [bid, g] of Object.entries(recGroups)){
      if (g.end < recCutoffSec) continue;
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

    // 4. Gaps > 5 min in indexed readings — cross-check pending /unindexed sessions & epoch=0 outage hwEvents!
    const parseFbKeyEpoch = (k) => {
      const m = String(k || '').match(/^e_(\d{10})_/);
      return m ? Number(m[1]) : 0;
    };
    const ledgerCutoffSec = Math.floor(Date.now() / 1000) - LOG_RETENTION_SEC;
    for (let i = 1; i < valid.length; i++){
      const ep1 = Math.round(valid[i - 1].epochMs / 1000);
      const ep2 = Math.round(valid[i].epochMs / 1000);
      if (ep2 < ledgerCutoffSec) continue; // >7d gaps are archived in /dataLossSummary
      const dt = ep2 - ep1;
      const gapSec = (typeof getGapThresholdMs === 'function') ? Math.round(getGapThresholdMs() / 1000) : 300;
      if (dt > gapSec){
        const key = 'dl_gap_' + ep1 + '_' + ep2;
        const estPts = Math.max(1, Math.round(dt / 60) - 1);
        // Check if pending /unindexed sessions cover this gap (proof ESP WAS recording!)
        const coveringUnidx = unidx.filter(([, u]) => {
          const lk = Number(u.lastKnownEpoch || 0);
          const up = Number(u.uploadEpoch || 0);
          const ex = Number(u.exactBootEpoch || 0);
          return (up >= ep1 - 120 && up <= ep2 + 300 && (lk === 0 || lk <= ep2)) || (ex >= ep1 && ex <= ep2);
        });
        const pendingPts = coveringUnidx.reduce((acc, [, u]) => acc + (Array.isArray(u.points) ? u.points.length : 0), 0);

        const inGapHw = hw.filter(e => {
          const eEp = Number(e.epoch || 0);
          if (eEp >= ep1 && eEp <= ep2) return true;
          if (eEp === 0){
            const kEp = parseFbKeyEpoch(e._fbKey);
            if (kEp >= ep1 && kEp <= ep2 + 300) return true;
          }
          return false;
        });
        const nearDht = inGapHw.some(e => String(e.device).toLowerCase() === 'dht22');
        const nearPwr = inGapHw.some(e => String(e.device).toLowerCase() === 'boot' && String(e.cause || '').toLowerCase().includes('brownout'));

        if (!map[key] || (pendingPts > 0 && map[key].category === 'lost_forever')){
          let cat, espRec, causeTxt;
          if (pendingPts > 0){
            cat = 'rtc_failure';
            espRec = true;
            causeTxt = 'ESP32 recorded ' + pendingPts + '/' + estPts + ' pts offline during ' + fmtDurShort(dt) + ' outage (ready in Un-Indexed Recovery' + (nearPwr ? ' · brownouts detected' : '') + ')';
          } else {
            cat = nearDht ? 'dht_failure' : (nearPwr ? 'low_power' : 'lost_forever');
            espRec = false;
            causeTxt = cat === 'lost_forever'
              ? ('Unrecovered gap (' + fmtDurShort(dt) + ', ~' + estPts + ' pts missing — ESP offline/no spool)')
              : ('Outage gap (' + fmtDurShort(dt) + ') matching ' + cat.replace('_', ' '));
          }
          const prevRow = map[key];
          const newPts = pendingPts > 0 ? pendingPts : estPts;
          const changed = !prevRow || prevRow.category !== cat || prevRow.pointsAffected !== newPts;
          map[key] = {
            _key: key, _saved: changed ? false : !!prevRow._saved,
            category: cat, startEpoch: ep1, endEpoch: ep2, durationSec: dt,
            espRecording: espRec, pointsAffected: newPts,
            bootId: '', cause: causeTxt, source: 'pwa_audit'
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

    // Deduplicated interval merger: prevents double/triple-counting when dl_gap_*, dl_dht_*, and esp32 rows overlap
    const mergeSpanSec = (spans) => {
      const clean = spans.filter(([a, b]) => a > 1600000000 && b > a).sort((x, y) => x[0] - y[0]);
      if (!clean.length) return 0;
      let total = 0, curS = clean[0][0], curE = clean[0][1];
      for (let i = 1; i < clean.length; i++){
        if (clean[i][0] <= curE) curE = Math.max(curE, clean[i][1]);
        else { total += (curE - curS); curS = clean[i][0]; curE = clean[i][1]; }
      }
      return total + (curE - curS);
    };
    // Helper: check if an interval actually has healthy readings inside (catches old forward-shifted dl_dht_* & false hw-i2c OK rtc_failure)
    const validRdgs = (typeof getValidSorted === 'function') ? getValidSorted() : [];
    const hasHealthyReadingsInside = (sEp, eEp) => {
      if (!validRdgs.length || eEp <= sEp + 120) return false;
      const sMs = (sEp + 60) * 1000, eMs = (eEp - 60) * 1000;
      let lo = 0, hi = validRdgs.length - 1, found = 0;
      while (lo <= hi){ const mid = (lo + hi) >> 1; if (validRdgs[mid].epochMs < sMs) lo = mid + 1; else hi = mid - 1; }
      for (let i = lo; i < validRdgs.length && validRdgs[i].epochMs <= eMs; i++){ found++; if (found >= 2) return true; }
      return false;
    };
    const cnt = { dht_failure: 0, low_power: 0, rtc_failure: 0, recovered: 0, lost_forever: 0 };
    let recPts = 0;
    const allLostSpans = [], pwrSpans = [], dhtSpans = [], unkSpans = [];
    for (const it of lossLedgerItems){
      const cat = it.category;
      const causeStr = String(it.cause || '');
      // Ignore false historical rtc_failure entries where RTC recovered while NTP was already recording
      if (cat === 'rtc_failure' && (causeStr.startsWith('hw-i2c OK') || causeStr.includes('auto-fixed via sw-i2c'))) continue;
      if (cnt[cat] !== undefined) cnt[cat]++;
      if (cat === 'recovered'){ recPts += Number(it.pointsAffected || 0); continue; }
      const sEp = Number(it.startEpoch || 0);
      const dur = Number(it.durationSec || 0);
      const eEp = Number(it.endEpoch || 0) > sEp ? Number(it.endEpoch) : (sEp + dur);
      if (dur <= 0 || sEp < 1600000000) continue;
      // Skip old forward-shifted dl_dht_* entries whose window actually contains healthy readings
      if (hasHealthyReadingsInside(sEp, eEp)) continue;
      if (cat === 'low_power' || cat === 'dht_failure' || cat === 'lost_forever'){
        allLostSpans.push([sEp, eEp]);
        if (cat === 'low_power') pwrSpans.push([sEp, eEp]);
        else if (cat === 'dht_failure') dhtSpans.push([sEp, eEp]);
        else unkSpans.push([sEp, eEp]);
      }
    }
    const arch = dataLossSummary || { archivedRecords: 0, cnt: {}, lostSec: 0, pwrSec: 0, dhtSec: 0, unkSec: 0, recoveredPts: 0 };
    const lostSec = mergeSpanSec(allLostSpans) + (Number(arch.lostSec) || 0);
    const pwrSec  = mergeSpanSec(pwrSpans) + (Number(arch.pwrSec) || 0);
    const dhtSec  = mergeSpanSec(dhtSpans) + (Number(arch.dhtSec) || 0);
    const unkSec  = mergeSpanSec(unkSpans) + (Number(arch.unkSec) || 0);
    const totalRecPts = recPts + (Number(arch.recoveredPts) || 0);
    const totalRecCnt = cnt.recovered + (Number(arch.cnt && arch.cnt.recovered) || 0);
    const totalRtcCnt = cnt.rtc_failure + (Number(arch.cnt && arch.cnt.rtc_failure) || 0);
    const lostPts = Math.round(lostSec / 60);
    const archRecs = Number(arch.archivedRecords) || 0;
    if (pillEl) pillEl.textContent = lossLedgerItems.length + ' (7d)' + (archRecs ? (' · ' + archRecs + ' archived') : '');
    if (recEl) recEl.textContent = '7d Raw · Lifetime Insights';

    if (sumEl){
      sumEl.innerHTML =
        '<div class="rollup-box"><div class="rollup-box-title">Recovered (Lifetime)</div><div class="rollup-box-val">' + totalRecPts + ' pts</div><div class="rollup-box-sub">Sessions: <b>' + totalRecCnt + '</b> · RTC Unset: <b>' + totalRtcCnt + '</b></div></div>' +
        '<div class="rollup-box"><div class="rollup-box-title">True Total Lost (Lifetime)</div><div class="rollup-box-val">' + fmtDurShort(lostSec) + '</div><div class="rollup-box-sub">~' + lostPts + ' pts · Power: <b>' + fmtDurShort(pwrSec) + '</b> · DHT: <b>' + fmtDurShort(dhtSec) + '</b> · Unk: <b>' + fmtDurShort(unkSec) + '</b></div></div>';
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
      const realBadge = '<span class="status-pill ' + (it.category === 'recovered' ? 'ok' : 'err') + '" style="font-size:10px;">REAL</span>';
      const savedBadge = realBadge + (it._saved ? '<span class="minimal-pill-hint">Saved</span>' : '<span class="minimal-pill-hint">Unsaved</span>');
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

  async function pruneLossLedgerOlderThan7d(){
    const host = (typeof getHost === 'function') ? getHost() : '';
    if (!host) return;
    try {
      const [rawLoss, rawSum] = await Promise.all([
        fetchJsonFast(appendAuthParam('https://' + host + '/dataLossLedger.json'), 4500),
        fetchJsonFast(appendAuthParam('https://' + host + '/dataLossSummary.json'), 4500)
      ]);
      if (rawSum && typeof rawSum === 'object'){
        dataLossSummary = Object.assign({ archivedRecords: 0, cnt: { dht_failure: 0, low_power: 0, rtc_failure: 0, recovered: 0, lost_forever: 0 }, lostSec: 0, pwrSec: 0, dhtSec: 0, unkSec: 0, recoveredPts: 0, lastPrunedAt: 0 }, rawSum);
        dataLossSummary.cnt = Object.assign({ dht_failure: 0, low_power: 0, rtc_failure: 0, recovered: 0, lost_forever: 0 }, rawSum.cnt || {});
      }
      if (!rawLoss || typeof rawLoss !== 'object') return;
      const cutoffSec = Math.floor(Date.now() / 1000) - LOG_RETENTION_SEC;
      const expired = [];
      for (const [k, it] of Object.entries(rawLoss)){
        if (!it || typeof it !== 'object') continue;
        const sEp = Number(it.startEpoch || 0);
        const eEp = Number(it.endEpoch || 0);
        const refEp = Math.max(sEp, eEp);
        if (refEp > 1600000000 && refEp < cutoffSec){
          expired.push([k, it]);
        }
      }
      if (!expired.length) return;

      const mergeSpan = (spans) => {
        const clean = spans.filter(([a, b]) => a > 1600000000 && b > a).sort((x, y) => x[0] - y[0]);
        if (!clean.length) return 0;
        let total = 0, curS = clean[0][0], curE = clean[0][1];
        for (let i = 1; i < clean.length; i++){
          if (clean[i][0] <= curE) curE = Math.max(curE, clean[i][1]);
          else { total += (curE - curS); curS = clean[i][0]; curE = clean[i][1]; }
        }
        return total + (curE - curS);
      };
      const allS = [], pwrS = [], dhtS = [], unkS = [];
      for (const [, it] of expired){
        const cat = it.category;
        const causeStr = String(it.cause || '');
        if (cat === 'rtc_failure' && (causeStr.startsWith('hw-i2c OK') || causeStr.includes('auto-fixed via sw-i2c'))) continue;
        dataLossSummary.archivedRecords = (Number(dataLossSummary.archivedRecords) || 0) + 1;
        if (dataLossSummary.cnt[cat] !== undefined) dataLossSummary.cnt[cat]++;
        if (cat === 'recovered'){ dataLossSummary.recoveredPts = (Number(dataLossSummary.recoveredPts) || 0) + Number(it.pointsAffected || 0); continue; }
        const sEp = Number(it.startEpoch || 0);
        const dur = Number(it.durationSec || 0);
        const eEp = Number(it.endEpoch || 0) > sEp ? Number(it.endEpoch) : (sEp + dur);
        if (dur > 0 && sEp > 1600000000){
          if (cat === 'low_power' || cat === 'dht_failure' || cat === 'lost_forever'){
            allS.push([sEp, eEp]);
            if (cat === 'low_power') pwrS.push([sEp, eEp]);
            else if (cat === 'dht_failure') dhtS.push([sEp, eEp]);
            else unkS.push([sEp, eEp]);
          }
        }
      }
      dataLossSummary.lostSec = (Number(dataLossSummary.lostSec) || 0) + mergeSpan(allS);
      dataLossSummary.pwrSec  = (Number(dataLossSummary.pwrSec) || 0)  + mergeSpan(pwrS);
      dataLossSummary.dhtSec  = (Number(dataLossSummary.dhtSec) || 0)  + mergeSpan(dhtS);
      dataLossSummary.unkSec  = (Number(dataLossSummary.unkSec) || 0)  + mergeSpan(unkS);
      dataLossSummary.lastPrunedAt = Math.floor(Date.now() / 1000);

      const sRes = await fetch(appendAuthParam('https://' + host + '/dataLossSummary.json'), {
        method: 'PUT',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify(dataLossSummary)
      });
      if (sRes.ok){
        const delPatch = {};
        for (const [k] of expired) delPatch[k] = null;
        await fetch(appendAuthParam('https://' + host + '/dataLossLedger.json'), {
          method: 'PATCH',
          headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify(delPatch)
        }).catch(() => {});
      }
    } catch(e){}
  }

  setTimeout(() => {
    pruneLossLedgerOlderThan7d().then(() => refreshCloudVault(false)).then(() => {
      buildLossLedgerFromLocalAndCloud();
      // Quietly persist any newly discovered (<7d) loss/recovery records to Firebase
      if (lossLedgerItems.some(it => !it._saved) && typeof getValidSorted === 'function' && getValidSorted().length > 0){
        auditAndSaveLossLedger(false);
      }
    });
  }, 3100);

  // Expose globally
  window.fetchHwEvents = fetchHwEvents;
  window.fetchUnindexedSessions = fetchUnindexedSessions;
  window.approveUnindexedPlacement = approveUnindexedPlacement;
  window.approveCustomUnindexed = approveCustomUnindexed;
  window.discardUnindexedSession = discardUnindexedSession;
  window.triggerEspUnindexedMatch = triggerEspUnindexedMatch;
  window.askGeminiForUnindexed = askGeminiForUnindexed;
  window.solveUnindexedSession = solveUnindexedSession;
  window.solveAnchoredBootSeqChain = solveAnchoredBootSeqChain;
  window.approveAllHighAccuracyUnindexed = approveAllHighAccuracyUnindexed;
  window.renderUnindexedRecoveryCard = renderUnindexedRecoveryCard;

  setTimeout(() => {
    renderHwEventsCard();
    fetchHwEvents();
    fetchUnindexedSessions();
  }, 2400);
})();
