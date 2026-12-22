// Room Logger — Chaos Lab: Cosmetic Fault Injection, Overlay Graphs & Algorithm Accuracy Meter (v3.24.0)
// Strictly isolated under /chaosLab/ in Firebase; NEVER modifies real /readings, /hwEvents, or /unindexed.
(function(){
  const CHAOS_LS = 'rl_chaos_runs_cache_v1';
  const CHAOS_RETENTION_SEC = 7 * 86400;
  let chaosRuns = [];
  let chaosArchivedMetrics = { count: 0, accSum: 0, errSum: 0, tempMaeSum: 0, tempMaeN: 0, humMaeSum: 0, humMaeN: 0, passCount: 0, lastPrunedAt: 0 };
  let activeRunId = null;
  let chaosTempChart = null;
  let chaosHumChart = null;
  let chaosLayerOpts = { gt: true, pred: true, faults: true };

  try {
    const cached = JSON.parse(localStorage.getItem(CHAOS_LS) || '[]');
    if (Array.isArray(cached)) chaosRuns = cached;
  } catch(e){}

  function getChaosPalette(){
    const t = document.documentElement.getAttribute('data-theme');
    if (t === 'atelier'){
      return {
        temp: '#9E6B43', tempBg: 'rgba(158,107,67,0.10)',
        hum: '#4A6B68', humBg: 'rgba(74,107,104,0.10)',
        predTemp: '#7C3AED', predHum: '#059669',
        fault: 'rgba(147,51,234,0.55)', faultBg: 'rgba(147,51,234,0.12)',
        grid: 'rgba(36,29,24,0.08)', xTicks: '#73685E'
      };
    }
    if (t === 'obsidian'){
      return {
        temp: '#FF8A5B', tempBg: 'rgba(255,138,91,0.08)',
        hum: '#4FC3E8', humBg: 'rgba(79,195,232,0.06)',
        predTemp: '#C084FC', predHum: '#34D399',
        fault: 'rgba(192,132,252,0.55)', faultBg: 'rgba(192,132,252,0.12)',
        grid: '#1A222C', xTicks: '#525C6B'
      };
    }
    return {
      temp: '#F5A66B', tempBg: 'rgba(245,166,107,0.12)',
      hum: '#7DC4E4', humBg: 'rgba(125,196,228,0.10)',
      predTemp: '#C084FC', predHum: '#34D399',
      fault: 'rgba(192,132,252,0.55)', faultBg: 'rgba(192,132,252,0.12)',
      grid: 'rgba(255,255,255,0.07)', xTicks: 'rgba(235,233,228,0.58)'
    };
  }

  function fmtChaosTick(ms, spanMs){
    const d = new Date(ms);
    if (spanMs <= 36 * 3600 * 1000){
      return d.toLocaleTimeString([], { hour: '2-digit', minute: '2-digit' });
    }
    return d.toLocaleDateString([], { month: 'short', day: 'numeric' }) + ' ' + d.toLocaleTimeString([], { hour: '2-digit', minute: '2-digit' });
  }

  function fmtShortTime(epSec){
    if (!epSec || epSec < 1600000000) return '—';
    return new Date(epSec * 1000).toLocaleTimeString([], { hour: '2-digit', minute: '2-digit', second: '2-digit' });
  }

  function computeRunMetrics(run){
    const chunks = Array.isArray(run.chunks) ? run.chunks : [];
    const gt = Array.isArray(run.groundTruth) ? run.groundTruth : [];
    if (!chunks.length) return { actualAcc: 0, meanErrSec: 0, tempMae: 0, humMae: 0 };

    const errs = chunks.map(c => Math.abs(Number(c.predStartEp || 0) - Number(c.trueStartEp || 0)));
    const meanErrSec = errs.reduce((a, b) => a + b, 0) / errs.length;
    const actualAcc = run.actualAccuracyPct !== undefined
      ? Number(run.actualAccuracyPct)
      : Math.max(0, Math.min(100, Math.round((100 - (meanErrSec / 18.0)) * 10) / 10));

    // Interpolate ground-truth at each predicted timestamp to compute real curve overlay MAE
    let tErrSum = 0, hErrSum = 0, nComp = 0;
    if (gt.length >= 2){
      for (const ch of chunks){
        const pts = Array.isArray(ch.points) ? ch.points : [];
        if (!pts.length) continue;
        const firstRel = pts[0].relSec;
        for (const p of pts){
          const predEp = Number(ch.predStartEp || 0) + (p.relSec - firstRel);
          // Find nearest ground-truth point
          let best = null, bestDt = Infinity;
          for (const g of gt){
            const dt = Math.abs(g.ep - predEp);
            if (dt < bestDt){ bestDt = dt; best = g; }
          }
          if (best && bestDt <= 1800){
            tErrSum += Math.abs(p.t - best.t);
            hErrSum += Math.abs(p.h - best.h);
            nComp++;
          }
        }
      }
    }
    return {
      actualAcc: Math.round(actualAcc * 10) / 10,
      meanErrSec: Math.round(meanErrSec * 10) / 10,
      tempMae: nComp ? Math.round((tErrSum / nComp) * 100) / 100 : null,
      humMae: nComp ? Math.round((hErrSum / nComp) * 100) / 100 : null
    };
  }

  function computeAggregateAccuracy(){
    const arch = chaosArchivedMetrics || { count: 0, accSum: 0, errSum: 0, tempMaeSum: 0, tempMaeN: 0, humMaeSum: 0, humMaeN: 0, passCount: 0, lastPrunedAt: 0 };
    const totalN = (Number(arch.count) || 0) + chaosRuns.length;
    if (!totalN){
      return { count: 0, activeCount: 0, archivedCount: 0, avgAcc: null, meanErrSec: 0, tempMae: 0, humMae: 0, passRate: 0, lastAt: 0, archived: arch };
    }
    let sumAcc = Number(arch.accSum) || 0;
    let sumErr = Number(arch.errSum) || 0;
    let sumTMae = Number(arch.tempMaeSum) || 0;
    let nTMae = Number(arch.tempMaeN) || 0;
    let sumHMae = Number(arch.humMaeSum) || 0;
    let nHMae = Number(arch.humMaeN) || 0;
    let pass = Number(arch.passCount) || 0;
    for (const r of chaosRuns){
      const m = computeRunMetrics(r);
      sumAcc += m.actualAcc;
      sumErr += m.meanErrSec;
      if (m.tempMae !== null && Number.isFinite(m.tempMae)){ sumTMae += m.tempMae; nTMae++; }
      if (m.humMae !== null && Number.isFinite(m.humMae)){ sumHMae += m.humMae; nHMae++; }
      if (m.actualAcc >= 90) pass++;
    }
    return {
      count: totalN,
      activeCount: chaosRuns.length,
      archivedCount: Number(arch.count) || 0,
      avgAcc: Math.round((sumAcc / totalN) * 10) / 10,
      meanErrSec: Math.round((sumErr / totalN) * 10) / 10,
      tempMae: nTMae ? Math.round((sumTMae / nTMae) * 100) / 100 : 0,
      humMae: nHMae ? Math.round((sumHMae / nHMae) * 100) / 100 : 0,
      passRate: Math.round((pass / totalN) * 100),
      lastAt: chaosRuns.length ? Number(chaosRuns[0].createdAt || 0) : Number(arch.lastPrunedAt || 0),
      archived: arch
    };
  }

  function renderAccuracyMeter(){
    const agg = computeAggregateAccuracy();
    const meterEl = document.getElementById('chaos-accuracy-meter');
    const pillEl = document.getElementById('chaos-acc-pill');
    const globalPill = document.getElementById('chaos-global-acc-pill');

    if (agg.count === 0){
      if (pillEl){ pillEl.textContent = 'No runs yet'; pillEl.className = 'minimal-pill-hint'; }
      if (globalPill){ globalPill.textContent = 'Algo Accuracy: —'; globalPill.className = 'minimal-pill-hint'; }
      if (meterEl){
        meterEl.innerHTML =
          '<div class="ota-meta" style="margin:0;">No Chaos Lab stress runs recorded yet. Tap <b>Start Chaos Test on ESP32</b> (safe to close app &amp; check back later) or <b>Run Instant Browser Stress Test</b> to benchmark placement accuracy against real indexed data.</div>';
      }
      return;
    }

    const cls = agg.avgAcc >= 90 ? 'ok' : (agg.avgAcc >= 75 ? 'warn' : 'err');
    const barColor = agg.avgAcc >= 90 ? '#22c55e' : (agg.avgAcc >= 75 ? '#f59e0b' : '#ef4444');
    if (pillEl){ pillEl.textContent = agg.avgAcc.toFixed(1) + '% avg (' + agg.count + ' runs)'; pillEl.className = 'status-pill ' + cls; }
    if (globalPill){ globalPill.textContent = 'Algo Accuracy ' + agg.avgAcc.toFixed(1) + '%'; globalPill.className = 'status-pill ' + cls; }

    if (meterEl){
      meterEl.innerHTML =
        '<div style="display:flex;align-items:center;justify-content:space-between;gap:8px;margin-bottom:6px;">' +
          '<span style="font-size:12px;font-weight:600;">Algorithm Prediction Accuracy Meter</span>' +
          '<span class="status-pill ' + cls + '">' + agg.avgAcc.toFixed(1) + '%</span>' +
        '</div>' +
        '<div style="height:8px;border-radius:999px;background:rgba(148,163,184,0.18);overflow:hidden;margin-bottom:8px;">' +
          '<div style="height:100%;width:' + Math.max(2, Math.min(100, agg.avgAcc)) + '%;background:' + barColor + ';border-radius:999px;transition:width 0.3s ease;"></div>' +
        '</div>' +
        '<div class="rollup-grid">' +
          '<div class="rollup-box"><div class="rollup-box-title">Timing Precision</div><div class="rollup-box-val">±' + agg.meanErrSec + 's</div><div class="rollup-box-sub">Pass ≥90%: <b>' + agg.passRate + '%</b> (' + agg.count + ' runs)</div></div>' +
          '<div class="rollup-box"><div class="rollup-box-title">Curve Overlay MAE</div><div class="rollup-box-val">' + agg.tempMae.toFixed(2) + '°C · ' + agg.humMae.toFixed(2) + '%</div><div class="rollup-box-sub">Cosmetic vs Ground Truth</div></div>' +
        '</div>';
    }
  }

  // Custom plugin for Cosmetic Fault Vertical Markers & Crosshair (visually distinct from REAL faults!)
  const chaosOverlayPlugin = {
    id: 'chaosOverlayPlugin',
    afterDraw(chart){
      const cfg = chart.options.plugins.chaosOverlay;
      if (!cfg) return;
      const { ctx, chartArea, scales } = chart;
      if (!chartArea || !scales || !scales.x) return;
      const { top, bottom, left, right } = chartArea;

      // Draw Cosmetic Fault Markers
      if (cfg.showFaults && Array.isArray(cfg.faults)){
        ctx.save();
        for (const f of cfg.faults){
          const x = scales.x.getPixelForValue(f.ep * 1000);
          if (x < left || x > right) continue;
          ctx.beginPath();
          ctx.setLineDash([4, 4]);
          ctx.strokeStyle = cfg.faultColor || 'rgba(192,132,252,0.65)';
          ctx.lineWidth = 1.5;
          ctx.moveTo(x, top);
          ctx.lineTo(x, bottom);
          ctx.stroke();

          ctx.setLineDash([]);
          ctx.fillStyle = cfg.faultBg || 'rgba(192,132,252,0.18)';
          const lbl = 'COSMETIC: ' + String(f.device || 'FAULT').toUpperCase();
          ctx.font = '600 9px "IBM Plex Mono", monospace';
          const tw = ctx.measureText(lbl).width + 8;
          const bx = Math.min(right - tw - 2, Math.max(left + 2, x - tw / 2));
          ctx.fillRect(bx, top + 3, tw, 14);
          ctx.fillStyle = cfg.faultColor || '#C084FC';
          ctx.fillText(lbl, bx + 4, top + 13);
        }
        ctx.restore();
      }

      // Draw active hover crosshair matching main charts
      const active = chart.getActiveElements();
      if (active && active.length){
        const x = active[0].element.x;
        if (x >= left && x <= right){
          ctx.save();
          ctx.beginPath();
          ctx.setLineDash([3, 3]);
          ctx.strokeStyle = 'rgba(148,163,184,0.45)';
          ctx.lineWidth = 1;
          ctx.moveTo(x, top);
          ctx.lineTo(x, bottom);
          ctx.stroke();
          ctx.restore();
        }
      }
    }
  };

  function makeChaosReadoutHandler(elId, unit){
    return function(ctx){
      const el = document.getElementById(elId);
      if (!el) return;
      const tt = ctx.tooltip;
      if (!tt || tt.opacity === 0 || !tt.dataPoints || !tt.dataPoints.length){
        el.innerHTML = '<span style="opacity:0.65;">Hover or tap chart to compare Real vs Cosmetic Predicted</span>';
        return;
      }
      const xMs = tt.dataPoints[0].parsed.x;
      const when = new Date(xMs).toLocaleTimeString([], { hour: '2-digit', minute: '2-digit', second: '2-digit' });
      const parts = tt.dataPoints.map(dp => {
        const lbl = dp.dataset.label || '';
        const val = dp.parsed.y !== null ? (dp.parsed.y.toFixed(1) + unit) : '—';
        return '<span style="color:' + dp.dataset.borderColor + ';font-weight:600;">' + escapeHtml(lbl) + ': ' + val + '</span>';
      });
      el.innerHTML = '<span>' + escapeHtml(when) + '</span> · ' + parts.join(' · ');
    };
  }

  function syncChaosCharts({ chart }){
    const other = (chart === chaosTempChart) ? chaosHumChart : chaosTempChart;
    if (!other || !chart.scales || !chart.scales.x) return;
    other.options.scales.x.min = chart.scales.x.min;
    other.options.scales.x.max = chart.scales.x.max;
    other.update('none');
  }

  function buildChaosOverlayChart(canvasId, readoutId, unit, gtPts, predPts, faults, colorGt, bgGt, colorPred){
    const canvas = document.getElementById(canvasId);
    if (!canvas || typeof Chart === 'undefined') return null;
    const pal = getChaosPalette();
    return new Chart(canvas.getContext('2d'), {
      type: 'line',
      data: {
        datasets: [
          {
            label: 'Real Ground Truth',
            data: chaosLayerOpts.gt ? gtPts : [],
            borderColor: colorGt,
            backgroundColor: bgGt,
            borderWidth: 2,
            tension: 0.22,
            pointRadius: 0,
            pointHoverRadius: 4,
            fill: true,
            parsing: false
          },
          {
            label: 'Cosmetic Predicted',
            data: chaosLayerOpts.pred ? predPts : [],
            borderColor: colorPred,
            backgroundColor: 'transparent',
            borderDash: [6, 3],
            borderWidth: 2.2,
            tension: 0.22,
            pointRadius: 2,
            pointHoverRadius: 5,
            pointBackgroundColor: colorPred,
            fill: false,
            parsing: false
          }
        ]
      },
      plugins: [chaosOverlayPlugin],
      options: {
        responsive: true,
        maintainAspectRatio: false,
        animation: false,
        events: ['mousemove', 'click', 'touchstart', 'touchmove'],
        interaction: { mode: 'nearest', axis: 'x', intersect: false },
        onClick(evt, _els, chart){
          const nearest = chart.getElementsAtEventForMode(evt, 'nearest', { axis: 'x', intersect: false }, false);
          if (nearest && nearest.length){
            chart.setActiveElements(nearest);
            chart.tooltip.setActiveElements(nearest, { x: evt.x, y: evt.y });
            chart.update('none');
          }
        },
        plugins: {
          legend: { display: false },
          chaosOverlay: {
            showFaults: chaosLayerOpts.faults,
            faults: faults || [],
            faultColor: pal.fault,
            faultBg: pal.faultBg
          },
          tooltip: {
            enabled: false,
            external: makeChaosReadoutHandler(readoutId, unit),
            filter: (item) => item.parsed.y !== null
          },
          zoom: {
            limits: { x: { min: 0, minRange: 5 * 60 * 1000 } },
            pan: { enabled: true, mode: 'xy', onPan: syncChaosCharts },
            zoom: {
              wheel: { enabled: true }, pinch: { enabled: true }, drag: { enabled: false },
              mode: 'xy', onZoom: syncChaosCharts
            }
          }
        },
        scales: {
          x: {
            type: 'linear',
            ticks: {
              color: pal.xTicks,
              font: { family: 'IBM Plex Mono', size: 10 },
              maxTicksLimit: 6,
              callback: function(v){ return fmtChaosTick(v, this.max - this.min); }
            },
            grid: { color: pal.grid }
          },
          y: {
            type: 'linear',
            position: 'left',
            ticks: { color: colorGt, font: { family: 'IBM Plex Mono', size: 10 }, padding: 4, maxTicksLimit: 6 },
            grid: { color: pal.grid }
          }
        }
      }
    });
  }

  function renderSelectedChaosRun(){
    const sel = document.getElementById('chaos-run-select');
    const detailEl = document.getElementById('chaos-run-detail');
    const wrapEl = document.getElementById('chaos-charts-wrap');

    if (!chaosRuns.length){
      if (sel) sel.innerHTML = '<option value="">No chaos runs yet</option>';
      if (wrapEl) wrapEl.style.display = 'none';
      if (detailEl) detailEl.innerHTML = '';
      return;
    }
    if (!activeRunId || !chaosRuns.some(r => r.id === activeRunId)){
      activeRunId = chaosRuns[0].id;
    }
    if (sel){
      sel.innerHTML = chaosRuns.map(r => {
        const m = computeRunMetrics(r);
        const dt = r.createdAt ? new Date(Number(r.createdAt) * 1000).toLocaleString() : r.id;
        const srcTag = r.source === 'esp32_auto' ? 'ESP Auto' : (r.source === 'esp32_manual' ? 'ESP Manual' : 'Browser Stress');
        return '<option value="' + escapeHtml(r.id) + '"' + (r.id === activeRunId ? ' selected' : '') + '>' +
          escapeHtml(dt + ' · ' + srcTag + ' · Acc ' + m.actualAcc + '% (±' + m.meanErrSec + 's)') + '</option>';
      }).join('');
    }

    const run = chaosRuns.find(r => r.id === activeRunId) || chaosRuns[0];
    const gt = Array.isArray(run.groundTruth) ? run.groundTruth : [];
    const chunks = Array.isArray(run.chunks) ? run.chunks : [];
    const faults = Array.isArray(run.cosmeticFaults) ? run.cosmeticFaults : [];

    // Build ground-truth and predicted overlay series (with null breaks between chunks)
    const gtTemp = gt.map(p => ({ x: p.ep * 1000, y: p.t }));
    const gtHum  = gt.map(p => ({ x: p.ep * 1000, y: p.h }));
    const predTemp = [], predHum = [];
    chunks.forEach((ch, ci) => {
      if (ci > 0){ predTemp.push({ x: (ch.predStartEp - 1) * 1000, y: null }); predHum.push({ x: (ch.predStartEp - 1) * 1000, y: null }); }
      const pts = Array.isArray(ch.points) ? ch.points : [];
      const r0 = pts.length ? pts[0].relSec : 0;
      for (const p of pts){
        const ep = Number(ch.predStartEp || 0) + (p.relSec - r0);
        predTemp.push({ x: ep * 1000, y: p.t });
        predHum.push({ x: ep * 1000, y: p.h });
      }
    });

    if (wrapEl) wrapEl.style.display = 'block';
    const pal = getChaosPalette();
    if (chaosTempChart){ chaosTempChart.destroy(); chaosTempChart = null; }
    if (chaosHumChart){ chaosHumChart.destroy(); chaosHumChart = null; }
    chaosTempChart = buildChaosOverlayChart('chaos-temp-chart', 'chaos-temp-readout', '°C', gtTemp, predTemp, faults, pal.temp, pal.tempBg, pal.predTemp);
    chaosHumChart  = buildChaosOverlayChart('chaos-hum-chart', 'chaos-hum-readout', '%', gtHum, predHum, faults, pal.hum, pal.humBg, pal.predHum);

    if (detailEl){
      const m = computeRunMetrics(run);
      const rows = chunks.map(ch => {
        const err = Math.abs(Number(ch.predStartEp || 0) - Number(ch.trueStartEp || 0));
        const cls = err <= 120 ? 'ok' : (err <= 300 ? 'warn' : 'err');
        const selfAcc = ch.predictedAccuracyPct !== undefined ? (Number(ch.predictedAccuracyPct).toFixed(1) + '%') : '—';
        return '<tr>' +
          '<td><code>' + escapeHtml(ch.bootId || 'chunk') + '</code> <span class="minimal-pill-hint">seq ' + Number(ch.bootSeq || 0) + '</span></td>' +
          '<td>' + escapeHtml(fmtShortTime(ch.trueStartEp)) + '</td>' +
          '<td>' + escapeHtml(fmtShortTime(ch.predStartEp)) + '</td>' +
          '<td><span class="status-pill ' + cls + '">±' + Math.round(err) + 's</span></td>' +
          '<td>' + escapeHtml(selfAcc) + '</td>' +
          '</tr>';
      }).join('');

      const faultRows = faults.map(f =>
        '<div class="hw-ev-row"><div class="hw-ev-head">' +
          '<span class="status-pill" style="background:rgba(192,132,252,0.18);color:var(--accent,#c084fc);border:1px solid var(--accent,#c084fc);">COSMETIC TEST</span>' +
          '<span class="hw-ev-dev">' + escapeHtml(String(f.device || 'fault').toUpperCase()) + '</span>' +
          '<span class="hw-ev-time">' + escapeHtml(fmtShortTime(f.ep)) + '</span></div>' +
          '<div class="hw-ev-cause">' + escapeHtml(f.cause || 'Injected synthetic fault') + '</div></div>'
      ).join('');

      detailEl.innerHTML =
        '<div class="ota-meta" style="margin:6px 0;">Run <b>' + escapeHtml(run.id) + '</b> · Dropped <b>' + Number(run.droppedPoints || 0) + '</b> real points cosmically · Mean Error <b>±' + m.meanErrSec + 's</b> · Actual Accuracy <b>' + m.actualAcc + '%</b> · <span style="color:var(--accent,#c084fc);font-weight:600;">100% Isolated Cosmetic Test (Real /readings untouched)</span></div>' +
        '<table class="rollup-table"><thead><tr><th>Cosmetic Chunk</th><th>True Time</th><th>Predicted</th><th>Error</th><th>Self Acc %</th></tr></thead><tbody>' + rows + '</tbody></table>' +
        '<div style="margin-top:8px;">' + faultRows + '</div>';
    }
  }

  async function saveChaosMetricsToFirebase(){
    const host = (typeof getHost === 'function') ? getHost() : '';
    if (!host) return;
    const agg = computeAggregateAccuracy();
    try {
      await fetch(appendAuthParam('https://' + host + '/chaosLab/metrics.json'), {
        method: 'PUT',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify(Object.assign({ updatedAt: Date.now(), cosmeticOnly: true }, agg))
      });
    } catch(e){}
  }

  async function fetchChaosLabRuns(showFeedback){
    const host = (typeof getHost === 'function') ? getHost() : '';
    if (!host){ renderAccuracyMeter(); renderSelectedChaosRun(); return; }
    try {
      const [runsRes, metRes] = await Promise.all([
        fetch(appendAuthParam('https://' + host + '/chaosLab/runs.json'), { cache: 'no-store' }),
        fetch(appendAuthParam('https://' + host + '/chaosLab/metrics.json'), { cache: 'no-store' }).catch(() => null)
      ]);
      if (metRes && metRes.ok){
        const mObj = await metRes.json();
        if (mObj && mObj.archived && typeof mObj.archived === 'object'){
          chaosArchivedMetrics = Object.assign(
            { count: 0, accSum: 0, errSum: 0, tempMaeSum: 0, tempMaeN: 0, humMaeSum: 0, humMaeN: 0, passCount: 0, lastPrunedAt: 0 },
            mObj.archived
          );
        }
      }
      if (runsRes.ok){
        const raw = await runsRes.json();
        if (raw && typeof raw === 'object'){
          const cutoffSec = Math.floor(Date.now() / 1000) - CHAOS_RETENTION_SEC;
          const active = [];
          const expiredEntries = [];
          for (const [k, r] of Object.entries(raw)){
            if (!r || !r.id || !Array.isArray(r.chunks)) continue;
            let ep = Number(r.createdAt || 0);
            if (ep > 1e12) ep = Math.floor(ep / 1000);
            if (ep > 1600000000 && ep < cutoffSec){
              expiredEntries.push([k, r]);
            } else {
              active.push(r);
            }
          }
          active.sort((a, b) => Number(b.createdAt || 0) - Number(a.createdAt || 0));
          chaosRuns = active;

          // 7-day auto-prune: fold expired runs into permanent /chaosLab/metrics.archived FIRST, then DELETE raw runs
          if (expiredEntries.length){
            for (const [, r] of expiredEntries){
              const m = computeRunMetrics(r);
              chaosArchivedMetrics.count = (Number(chaosArchivedMetrics.count) || 0) + 1;
              chaosArchivedMetrics.accSum = (Number(chaosArchivedMetrics.accSum) || 0) + m.actualAcc;
              chaosArchivedMetrics.errSum = (Number(chaosArchivedMetrics.errSum) || 0) + m.meanErrSec;
              if (m.tempMae !== null && Number.isFinite(m.tempMae)){
                chaosArchivedMetrics.tempMaeSum = (Number(chaosArchivedMetrics.tempMaeSum) || 0) + m.tempMae;
                chaosArchivedMetrics.tempMaeN = (Number(chaosArchivedMetrics.tempMaeN) || 0) + 1;
              }
              if (m.humMae !== null && Number.isFinite(m.humMae)){
                chaosArchivedMetrics.humMaeSum = (Number(chaosArchivedMetrics.humMaeSum) || 0) + m.humMae;
                chaosArchivedMetrics.humMaeN = (Number(chaosArchivedMetrics.humMaeN) || 0) + 1;
              }
              if (m.actualAcc >= 90) chaosArchivedMetrics.passCount = (Number(chaosArchivedMetrics.passCount) || 0) + 1;
            }
            chaosArchivedMetrics.lastPrunedAt = Math.floor(Date.now() / 1000);
            const agg = computeAggregateAccuracy();
            const mSave = await fetch(appendAuthParam('https://' + host + '/chaosLab/metrics.json'), {
              method: 'PUT',
              headers: { 'Content-Type': 'application/json' },
              body: JSON.stringify(Object.assign({ updatedAt: Date.now(), cosmeticOnly: true }, agg))
            });
            if (mSave.ok){
              const delPatch = {};
              for (const [k] of expiredEntries) delPatch[k] = null;
              await fetch(appendAuthParam('https://' + host + '/chaosLab/runs.json'), {
                method: 'PATCH',
                headers: { 'Content-Type': 'application/json' },
                body: JSON.stringify(delPatch)
              }).catch(() => {});
            }
          }
          try { localStorage.setItem(CHAOS_LS, JSON.stringify(chaosRuns.slice(0, 20))); } catch(e){}
        } else {
          chaosRuns = [];
        }
      }
      renderAccuracyMeter();
      renderSelectedChaosRun();
      if (showFeedback && typeof showToast === 'function') showToast('Loaded ' + chaosRuns.length + ' recent Chaos Lab run(s) (+ ' + (chaosArchivedMetrics.count || 0) + ' archived in insights)');
    } catch(e){
      if (showFeedback && typeof showToast === 'function') showToast('Chaos Lab fetch failed: ' + e.message);
    }
  }

  // Instant browser-side harsh stress test picking RANDOM windows & RANDOM chunks from RANDOM places across history!
  async function runBrowserChaosStressTest(){
    const valid = (typeof getValidSorted === 'function') ? getValidSorted() : [];
    if (valid.length < 45){
      if (typeof showToast === 'function') showToast('Need at least 45 indexed readings loaded to run a Chaos stress test');
      return;
    }
    if (typeof window.solveAnchoredBootSeqChain !== 'function'){
      if (typeof showToast === 'function') showToast('Recovery solver not ready yet');
      return;
    }

    const randInt = (lo, hi) => lo + Math.floor(Math.random() * (hi - lo + 1));
    const allPts = valid.map(r => ({
      ep: Math.round(r.epochMs / 1000),
      t: Number(r.temp !== undefined ? r.temp : r.t),
      h: Number(r.hum !== undefined ? r.hum : r.h)
    }));

    // Split history into clean contiguous segments (no internal real gap > 15 min) so ground truth is 100% pure
    const cleanSegs = [];
    let segStart = 0;
    for (let i = 1; i < allPts.length; i++){
      if (allPts[i].ep - allPts[i - 1].ep > 900){
        if (i - segStart >= 45) cleanSegs.push([segStart, i]);
        segStart = i;
      }
    }
    if (allPts.length - segStart >= 45) cleanSegs.push([segStart, allPts.length]);

    let slice;
    if (cleanSegs.length){
      // Weight segment choice by available length, then pick a RANDOM slice inside it
      const pickedSeg = cleanSegs[randInt(0, cleanSegs.length - 1)];
      const segLen = pickedSeg[1] - pickedSeg[0];
      const winLen = Math.min(segLen, randInt(75, Math.min(155, segLen)));
      const maxOffset = Math.max(0, segLen - winLen);
      const startOff = pickedSeg[0] + randInt(0, maxOffset);
      slice = allPts.slice(startOff, startOff + winLen);
    } else {
      const winLen = Math.min(allPts.length, randInt(70, 140));
      const startOff = randInt(0, Math.max(0, allPts.length - winLen));
      slice = allPts.slice(startOff, startOff + winLen);
    }

    const N = slice.length;
    const anchorL = randInt(5, 8);
    const anchorR = N - randInt(5, 8);
    const mid = anchorR - anchorL;

    // Randomize chunk count safely bounded by mid so droppedTotal + keepTotal === mid
    const maxChunks = Math.max(2, Math.min(5, Math.floor((mid - 4) / 3)));
    const numChunks = randInt(Math.min(3, maxChunks), maxChunks);
    const numHoles = numChunks + 1;
    const maxDrop = Math.max(numHoles, mid - numChunks * 2);
    const targetDrop = Math.min(maxDrop, Math.max(numHoles, Math.round(mid * (0.18 + Math.random() * 0.14))));
    const holes = Array.from({ length: numHoles }, () => 1);
    let remDrop = Math.max(0, targetDrop - numHoles);
    while (remDrop > 0){
      holes[randInt(0, numHoles - 1)]++;
      remDrop--;
    }
    const droppedTotal = holes.reduce((a, b) => a + b, 0);
    const keepTotal = mid - droppedTotal;

    // Randomize chunk lengths (each at least 2 points)
    const cLens = Array.from({ length: numChunks }, () => 2);
    let remKeep = keepTotal - numChunks * 2;
    while (remKeep > 0){
      cLens[randInt(0, numChunks - 1)]++;
      remKeep--;
    }

    const syntheticSessions = [];
    const metaTrue = [];
    let cursor = anchorL;
    let bootSeq = randInt(8, 22);
    const dhtChunkIdx = randInt(0, numChunks - 1);
    const dhtDelaySec = randInt(95, 205);
    const lockLastChunk = Math.random() < 0.35; // 65% fully blind, 35% last-chunk NTP lock

    for (let k = 0; k < numChunks; k++){
      cursor += holes[k];
      const sIdx = cursor;
      const eIdx = Math.min(anchorR - 1, sIdx + cLens[k] - 1);
      cursor = eIdx + 1;
      if (eIdx < sIdx) continue;
      if (k > 0) bootSeq += Math.max(2, holes[k] * 2);
      const firstRel = (k === dhtChunkIdx) ? dhtDelaySec : randInt(11, 22);
      const pts = [];
      for (let i = sIdx; i <= eIdx; i++){
        pts.push({ relSec: firstRel + (slice[i].ep - slice[sIdx].ep), t: slice[i].t, h: slice[i].h });
      }
      const bid = 'chaos_b' + (k + 1);
      const isExact = (lockLastChunk && k === numChunks - 1);
      syntheticSessions.push({
        bootId: bid,
        bootSeq,
        prevBootId: k > 0 ? ('chaos_b' + k) : 'chaos_b0',
        lastKnownEpoch: slice[anchorL - 1].ep,
        uploadEpoch: slice[anchorR].ep + 10,
        exactBootEpoch: isExact ? (slice[sIdx].ep - firstRel) : 0,
        points: pts
      });
      metaTrue.push({ bid, bootSeq, trueStartEp: slice[sIdx].ep, trueEndEp: slice[eIdx].ep, pts });
    }

    // Build masked validReadings (with the cosmetic outage window removed so the solver has ZERO cheating access!)
    const gBeforeEp = slice[anchorL - 1].ep;
    const gAfterEp  = slice[anchorR].ep;
    const maskedValid = valid.filter(r => {
      const ep = Math.round(r.epochMs / 1000);
      return ep <= gBeforeEp || ep >= gAfterEp;
    });

    const dhtEp = metaTrue[dhtChunkIdx] ? metaTrue[dhtChunkIdx].trueStartEp : (gBeforeEp + 120);
    const stormEp = metaTrue[Math.min(1, metaTrue.length - 1)] ? metaTrue[Math.min(1, metaTrue.length - 1)].trueStartEp : (gBeforeEp + 600);
    const cosmeticFaults = [
      { cosmetic: true, device: 'rtc', cause: 'COSMETIC TEST: Random slice (' + new Date(gBeforeEp * 1000).toLocaleDateString() + ') — shaved timestamps (RTC=2000-0-0 & No NTP)', ep: gBeforeEp + 15 },
      { cosmetic: true, device: 'dht22', cause: 'COSMETIC TEST: Injected DHT22 NaN/timeout + ' + dhtDelaySec + 's bus recovery on chunk #' + (dhtChunkIdx + 1), ep: dhtEp },
      { cosmetic: true, device: 'boot', cause: 'COSMETIC TEST: Injected Brownout/Watchdog storm & dropped ' + droppedTotal + ' real points across ' + numHoles + ' random holes (' + numChunks + ' chunks)', ep: stormEp }
    ];
    const fakeHw = metaTrue.map(m => ({ bootId: m.bid, device: 'boot', epoch: 0, cosmetic: true }));

    // Run our real algorithm on the broken cosmetic data!
    const solved = window.solveAnchoredBootSeqChain(syntheticSessions, maskedValid, fakeHw) || {};
    const outChunks = metaTrue.map(m => {
      const p = solved[m.bid] || { startEpoch: gBeforeEp + 60, endEpoch: gBeforeEp + 120, accuracyPct: 50 };
      const errSec = Math.abs(p.startEpoch - m.trueStartEp);
      return {
        bootId: m.bid,
        bootSeq: m.bootSeq,
        cosmetic: true,
        trueStartEp: m.trueStartEp,
        trueEndEp: m.trueEndEp,
        predStartEp: p.startEpoch,
        predEndEp: p.endEpoch,
        errSec,
        predictedAccuracyPct: p.accuracyPct,
        points: m.pts
      };
    });

    const meanErrSec = outChunks.reduce((a, c) => a + c.errSec, 0) / Math.max(1, outChunks.length);
    const actualAccuracyPct = Math.max(0, Math.min(100, Math.round((100 - (meanErrSec / 18.0)) * 10) / 10));
    const nowEp = Math.floor(Date.now() / 1000);
    const runObj = {
      id: 'chaos_' + Date.now() + '_' + Math.random().toString(36).slice(2, 6),
      cosmetic: true,
      synthetic: true,
      source: 'browser_stress',
      createdAt: nowEp,
      gBeforeEp,
      gAfterEp,
      meanErrSec: Math.round(meanErrSec * 10) / 10,
      actualAccuracyPct,
      droppedPoints: droppedTotal,
      cosmeticFaults,
      groundTruth: slice,
      chunks: outChunks
    };

    chaosRuns = [runObj, ...chaosRuns.filter(r => r.id !== runObj.id)].slice(0, 25);
    activeRunId = runObj.id;
    try { localStorage.setItem(CHAOS_LS, JSON.stringify(chaosRuns)); } catch(e){}
    renderAccuracyMeter();
    renderSelectedChaosRun();

    // Persist to Firebase /chaosLab/runs/<id>.json + metrics
    const host = (typeof getHost === 'function') ? getHost() : '';
    if (host){
      try {
        const res = await fetch(appendAuthParam('https://' + host + '/chaosLab/runs/' + encodeURIComponent(runObj.id) + '.json'), {
          method: 'PUT',
          headers: { 'Content-Type': 'application/json' },
          body: JSON.stringify(runObj)
        });
        if (res.ok) await saveChaosMetricsToFirebase();
      } catch(e){}
    }
    if (typeof showToast === 'function'){
      showToast('Chaos test done! Accuracy ' + actualAccuracyPct + '% (±' + Math.round(meanErrSec) + 's across ' + outChunks.length + ' broken chunks)');
    }
    return runObj;
  }

  function triggerEspChaosTest(){
    if (typeof sendCloudCommand !== 'function'){ showToast('Cloud queue unavailable'); return; }
    sendCloudCommand({ action: 'runChaosTest' }, 'Starting Chaos Lab cosmetic stress test on ESP32 (safe to close app & check back later)…', 'home-actions');
    setTimeout(() => fetchChaosLabRuns(false), 6500);
  }

  function toggleEspChaosAuto(checked){
    if (typeof sendCloudCommand !== 'function'){ showToast('Cloud queue unavailable'); return; }
    sendCloudCommand({ action: 'setChaosAuto', enabled: !!checked }, checked ? 'Enabling low-priority 6h Auto Chaos on ESP32…' : 'Disabling Auto Chaos on ESP32…', 'home-actions');
  }

  function selectChaosRun(runId){
    activeRunId = runId;
    renderSelectedChaosRun();
  }

  function toggleChaosLayer(key, checked){
    chaosLayerOpts[key] = !!checked;
    renderSelectedChaosRun();
  }

  function resetChaosZoom(){
    if (chaosTempChart && typeof chaosTempChart.resetZoom === 'function') chaosTempChart.resetZoom();
    if (chaosHumChart && typeof chaosHumChart.resetZoom === 'function') chaosHumChart.resetZoom();
  }

  function syncChaosAutoCheckbox(statusObj){
    const cb = document.getElementById('chaos-auto-toggle');
    if (cb && statusObj && typeof statusObj.chaosAuto === 'boolean'){
      cb.checked = statusObj.chaosAuto;
    }
  }

  window.fetchChaosLabRuns = fetchChaosLabRuns;
  window.runBrowserChaosStressTest = runBrowserChaosStressTest;
  window.triggerEspChaosTest = triggerEspChaosTest;
  window.toggleEspChaosAuto = toggleEspChaosAuto;
  window.selectChaosRun = selectChaosRun;
  window.toggleChaosLayer = toggleChaosLayer;
  window.resetChaosZoom = resetChaosZoom;
  window.syncChaosAutoCheckbox = syncChaosAutoCheckbox;

  setTimeout(() => {
    renderAccuracyMeter();
    fetchChaosLabRuns(false);
  }, 2900);
})();
