<!-- VERSION RULE: Bump the app version by +1 (e.g. 4.0.1 -> 4.0.2 across app-version.json, ui.js, index.html, sw.js, build.gradle.kts) on EVERY edit, even a single line or word change. -->
## v4.0.2
- **Battery Graph Y-Axis & Canvas ID Fixes (`charts.js`)**: Fixed `'chart-batt-pct'` / `'chart-batt-volt'` canvas ID mismatches (`rt-` prefix) so `hwEventsOverlayPlugin` skips battery charts and `onViewChanged` applies `0.02 V` Y-zoom sensitivity to Battery Voltage; lowered Battery Voltage Y-axis floor from `2.8 V` to `2.0 V` so brownout sags aren't clipped; fixed `applyYAxisBounds()` floor/ceiling clamping to preserve full `minSpan` and anchored Battery % to an honest `0–100%` default scale.
- **Wi-Fi TX Sag Rejection & Slope Despiking (`room_logger.ino` v3.32.1 `#42`)**: Spread `readAdcPinVolts()` across `24 × 3 ms` (~72 ms) with asymmetric outlier trimming (drop 8 lowest TX-sag samples + 4 highest spikes), and added a 3-point median filter in `computeBattSlope()` so brief brownout/TX dips don't corrupt `mV/hr` slope detection.
- **Service Worker (`sw.js` `shell-v81`)**: Bumped cache version and added `master.js?v=4.0.2` to precache assets.

## v4.0.1
- **12-Hour Widget Time**: Android home-screen widgets now display timestamps in 12-hour format (`h:mm a`, e.g. `11:22 PM`).
- **Mandatory Version-Bump Clause**: Added a version-bump reminder header across all project source files.

## v4.0.0
- **Master Key & Device Access Vault (`master.js`)**: Eliminates manually entering 5 separate keys/IDs across new logins. Lock all keys (Firebase RTDB host & secret, Gemini API key, GitHub repo/branch/PAT, Firmware repo/path/token, location coordinates) under one PBKDF2-SHA256 + AES-256-GCM Master Password, approve new logins from Manage Devices via end-to-end RSA-OAEP key delivery (Grant Master + All Keys or Send All Keys), export/import a single encrypted `RLMK1.` Master Setup Key, and remotely sign out or block devices. — APK Persistence, GitHub Self-Updating Web OTA, In-Place Upgrades, Download Notifications & Sharp Widget Graphs
- **Bulletproof APK Settings Persistence**: Fixed `LocalAssetServer` port binding with `SO_REUSEADDR` + retry loop AND added a native Android `SharedPreferences` key-value mirror (`AndroidBridge.getAllNativeKv/setNativeKv/removeNativeKv`) so RTDB host/secret, GitHub repo/branch/PAT, outdoor weather coordinates, Gemini key, and all preferences survive app restarts, port changes, and updates. Wired immediate `input` + `change` persistence on all credential and coordinate fields.
- **Widget Missing-Key & Auth Alerts**: Android home-screen widgets (Compact, Full, Slim) now explicitly detect and report missing Firebase host, missing RTDB auth key (`HTTP 401/403`), rejected keys, and network errors instead of showing blank dashes.
- **GitHub Self-Updating APK (Web OTA)**: Added `WebOtaManager` to the Android APK so pushing dashboard updates (`index.html`, `*.js`, `*.css`, `app-version.json`) to GitHub automatically downloads and applies them inside the APK without downloading or reinstalling a new APK. Disabled Service Worker caching inside the APK so OTA updates apply cleanly.
- **In-Place APK Upgrades ("Update on Install")**: Switched `.github/workflows/build-apk.yml` and `build.gradle.kts` from ephemeral debug signing to a persistent release keystore (`roomlogger-release.jks`, with optional GitHub Secret override) and monotonic `versionCode`, so future APK releases update seamlessly over the existing app without uninstalling.
- **Download Notifications**: Added `POST_NOTIFICATIONS` permission, a dedicated `Downloads` notification channel, `DownloadManager.ACTION_DOWNLOAD_COMPLETE` completion monitoring, `HTMLAnchorElement.prototype.click` blob/data interception (fixing detached `<a>` exports), and rich Android status-bar notifications + toasts confirming download success (with file size and tap-to-open) or failure.
- **Razor-Sharp High-DPI Widget Graphs**: Upgraded widget sparkline rendering to match actual widget dimensions (`AppWidgetManager.getAppWidgetOptions` + `onAppWidgetOptionsChanged`) at native 3x+ pixel density with density-scaled strokes and `fitCenter` scaling.
- **Bug Fixes**: Fixed `syncAndroidWidgets()` reading nonexistent `#hero-mold`/`#mold-level` IDs and filtering `r.t` instead of `r.epochMs` (which truncated 24h widget sparklines to 48 minutes); fixed `fetchFirmwareInfo()` and `checkAppUpdate()` hitting `127.0.0.1` instead of GitHub inside the APK; fixed `ui.js`/`index.html` vs `app-version.json` version mismatch; fixed `hourly48h.hours` object/array parsing and mold level badge colors in `WidgetDataManager`.

## v3.37.2
- **Non-blocking Async Direct LAN (`MainActivity.kt`, `cloud.js`)**: Moved `AndroidBridge` LAN HTTP calls onto a background `ExecutorService` (`lanRequestAsync` + Promise callback) so off-Wi-Fi / sleeping-ESP32 commands never freeze the WebView UI, and expanded Direct LAN coverage to `setAdminCredentials`, `setFirebaseConfig`, and `formatFs`.
- **Safe OTA Routing & Concurrency Guard (`cloud.js`, `room_logger.ino`)**: Routed `otaUrl` exclusively through Firebase so 20–45 s flashes never hit HTTP read timeouts and double-queue a duplicate OTA, and added an `otaInProgress` HTTP 409 guard to `POST /update-url`.
- **ESP Web UI Theme & Accessibility Fixes (`MainActivity.kt`)**: Enabled light status/navigation bar icons for the *Atelier* theme via `WindowInsetsControllerCompat`, fixed WCAG button text contrast (`#0B0F14` on warm accents), preserved semantic button classes (`sec`, `ok`, `err`, `remove-btn`), stopped wrapping nested `<form>`s in double cards, and excluded checkboxes/radios/range sliders from text-input box styling.
- **Per-Host ESP Credentials & Clear Password UI (`MainActivity.kt`, `index.html`, `cloud.js`)**: Scoped saved credentials per LAN host (preventing Hub credentials from being sent blindly to other LAN devices/C3) and wired a **Clear Password** button in the APK Direct LAN card to `AndroidBridge.clearEspPass()`.
- **Cleanup & Icon Polish (`cloud.js`, `room_logger.ino`, `build-apk.yml`)**: Removed 9 orphaned legacy telemetry DOM hooks from `cloud.js`, corrected the stale `"240 MHz"` → `"160 MHz"` Normal-mode message in `room_logger.ino`, and generated `ic_launcher_foreground.png` on a transparent canvas for Android adaptive icon parallax.

## v3.37.1 (Android APK Adaptive Launcher Icon Synced to Website Icon)
- **Android APK Adaptive Icon (`android_app/app/src/main/res/`)**: Added full Android 8+ adaptive launcher icons (`mipmap-anydpi-v26/ic_launcher.xml`, `ic_launcher_round.xml`, `drawable-nodpi/ic_launcher_foreground.png`, `values/ic_launcher_background.xml`) plus properly scaled `ic_launcher.png` and `ic_launcher_round.png` across `mdpi`–`xxxhdpi` generated directly from the website's `icon-maskable-512.png` / `icon-512.png`, and added `android:roundIcon="@mipmap/ic_launcher_round"` to `AndroidManifest.xml`.
- **CI Auto-Sync (`.github/workflows/build-apk.yml`)**: Added a build step that automatically regenerates the APK's adaptive and legacy launcher icons from the repository's live website icon (`icon-maskable-512.png` / `icon-512.png`) on every build, and added `icon-*.png` / `favicon-48.png` / `apple-touch-icon.png` to the workflow push triggers.
- **Preserved**: Kept the `EspThemePalette` refactor in `MainActivity.kt` from your `v3.37.0 (1)` zip.

## v3.37.0 (2026-12-24)
- Added Android APK Direct LAN mode, silent HTTP Basic Auth auto-login (`onReceivedHttpAuthRequest`), and automatic dashboard theme CSS overlay (Atelier / Kinetic / Obsidian) plus floating `← Dashboard` button on ESP32 and ESP32-C3 Mini web pages.
- Added native `AndroidBridge.lanRequest()` fast-path in `cloud.js` so supported controls (`setPowerMode`, `addWifi`, `setPreferredWifi`, `setOpenFallback`, `otaUrl`) execute directly over LAN in milliseconds on home Wi-Fi and automatically fall back to Firebase when away.

## v3.36.2 (2026-12-24)
- Fixed all graphs failing to load earlier readings when panning left, zooming out, or switching time ranges: replaced exponentially growing `limitToLast` tail re-downloads with true cursor-based backward paging (`endAt` on `t` with bounded `$key` fallback), coalesced concurrent fetches via `olderFetchPromise`, and added multi-page progressive loading in `onViewChanged()` and `applyRangeSelection()`.

## v3.36.1 (2026-12-23)
- Fixed `.github/workflows/build-apk.yml` version sync step so `versionName` keeps its quotes in `android_app/app/build.gradle.kts`.

## v3.36.0 (2026-12-23)
- Added native Android WebView app project (`android_app/`) with built-in local HTTP server (`http://127.0.0.1:48321`), cleartext LAN HTTP + mixed-content support, file picker, and `Downloads/` export bridge to bypass browser HTTPS blockages.
- Added `.github/workflows/build-apk.yml` to automatically bundle the dashboard and build/publish `apk/RoomLogger.apk` on GitHub Actions.

## v3.35.0 (Reliable C3 Direct Cloud OTA + OLED Grid Aliasing Fix — `c3_node.ino` v2.5.3 `#15`)
- **C3 Direct Cloud OTA (`c3_node.ino` & `cloud.js`)**:
  - Added cache-busters (`?_=<ts>`) to `c3_version.json` and `c3_latest.bin` so GitHub's 5-minute CDN cache no longer hides new builds.
  - Added automatic **GitHub Pages fallback** (`metro-pencil.github.io/Fetch/firmware/c3_latest.bin`) + `WiFi.setSleep(false)` + `setHandshakeTimeout(15)` when `raw.githubusercontent.com` returns `HTTP -1`.
  - Dashboard now re-checks GitHub `c3_version.json` every 15s (instead of caching once per page load), manual dashboard updates pass `force: true` so they aren't silently skipped, and C3 auto-checks GitHub every **2 min** (down from 10 min).
- **OLED High-Res Image Conversion**: Unchecked **Crisp Pixels (Pixel Art)** by default so high-resolution JPGs downscale smoothly without aliasing faint graph-paper grid lines.

## v3.34.2 (C3 Editable Login Credentials & Disable-Password Option — `c3_node.ino` v2.5.2 `#14`)
- **Login & Password Card (`/`)**: Added an NVS-backed **Login & Password** section on the C3 home page (`POST /auth/save`) to change the web UI username and password at any time, plus a **Require Login Password** toggle to disable authentication completely when desired.

## v3.34.1 (OLED 1:1 Pixel-Exact Preview & Solid B&W Fix — `c3_node.ino` v2.5.1 `#13`)
- **Solid Single-Color B&W Conversion**: Switched default from Floyd-Steinberg dithering to **Solid B&W (Auto Otsu)** plus **Solid B&W (Manual)**, and added **Crisp Pixels (No Blur)** (`imageSmoothingEnabled = false`) so uniform backgrounds and B&W pixel art stay 100% solid with zero stray dots. Fixed Floyd-Steinberg brightness offset and near-black/near-white deadzone clamping when photo dithering is selected.
- **Exact 1:1 OLED Preview + `/api/oled/info`**: Added `GET /api/oled/info` so the web UI queries the C3's live OLED dimensions (`128×64`), renders the preview canvas **bit-for-bit directly from the packed 1-bit OLED buffer**, and locks CSS display to exact **1× (`128×64 px`)** or **2× (`256×128 px`)** integer scaling instead of fractional stretching.

## v3.34.0 (ESP32-C3 OLED Picture & Live Video Streaming — `c3_node.ino` v2.5.0 `#12`)
- **Browser-Side 128×64 B&W Converter (`/oled`)**: Attach any image (JPG/PNG/GIF/WebP) or video (MP4/WebM/MOV) right in the C3 web UI. Converts in-browser to an exact 128×64 1-bit SSD1306 framebuffer with live blue-on-black OLED preview, Fit Mode (`Contain` / `Cover` / `Stretch`), `Floyd-Steinberg` dithering or `Threshold`, brightness slider, and B&W invert.
- **Live Video Streaming (`POST /api/oled/frame`)**: Streams 128×64 1-bit frames sequentially over local Wi-Fi at selectable 5–15 FPS with loop support and live FPS readout; upgraded `oledFlush()` to 32-byte I2C bursts for faster refresh.
- **Clean Mode Switching**: Pauses text marquee automatically while displaying an image or video, and resumes text mode immediately when you click **Show on OLED**.

## v3.33.1 (Keep Chaos Lab Runs Permanently)
- **Chaos Lab (`/chaosLab/runs`)**: Reverted 7-day auto-pruning — all Chaos Lab runs are now stored permanently in Firebase.
- **Hardware Events & Data Loss Ledger**: Retains 7-day raw auto-pruning with permanent lifetime insights in `/hwEventsSummary` and `/dataLossSummary`.
- **Firmware untouched**: `room_logger/room_logger.ino` stays at `v3.32.0` (`#41`).

## v3.33.0 (7-Day Auto-Retention + Permanent Lifetime Insights Rollup)
- **Chaos Lab (`/chaosLab/runs` → `/chaosLab/metrics`)**: Automatically archives and deletes raw chaos runs older than **7 days** after folding their accuracy, error, MAE, and pass counts into `/chaosLab/metrics.archived`. Lifetime accuracy meter reflects 100% of all runs forever.
- **Hardware Events (`/hwEvents` → `/hwEventsSummary`)**: Automatically rolls up and deletes raw boot/fault events older than **7 days** into `/hwEventsSummary.json` (preserving brownout, watchdog, OTA, DHT22, RTC, panic, and downtime totals) and displays a **Lifetime Archived** banner above the 7-day log.
- **Data Loss Ledger (`/dataLossLedger` → `/dataLossSummary`)**: Automatically rolls up and deletes records older than **7 days** into `/dataLossSummary.json` (preserving deduplicated lost-time and recovered-point totals), and scopes local gap auditing to the last 7 days so pruned gaps are never re-created.
- **Firmware untouched**: `room_logger/room_logger.ino` stays at `v3.32.0` (`#41`).

## v3.32.0 (Voltage-Slope Charge Detection — No D35 Divider Needed)
- **Firmware (`room_logger.ino` v3.32.0 `#41`)**:
  - Removed the unused `GPIO 35` wall-sense ADC divider (`WALL_ADC_PIN` / `WALL_DIVIDER_RATIO`) that produced a floating `0.28 V` floor when unwired.
  - Added an on-device rolling 32-sample battery-voltage (`bv`) linear-regression slope tracker (`mV/hr` over a 5–45 min window) to detect **Charging** (`≥ +12 mV/hr` & `≥ +15 mV`), **Full** (`≥ 4.14 V` holding), **Discharging / On Battery** (`≤ −12 mV/hr` & `≤ −15 mV`), and **Holding / Steady** states automatically.
  - Reports fixed `5.00 V` (`WALL_NOMINAL_V`) when charging/full and `0.00 V` on battery, plus `slopeMvHr`, `slopeValid`, and `detectMode: "bv-slope"` in `/status.json` (and `bs` slope in `/readings`).
- **Dashboard (`charts.js`, `index.html`, `sw.js` `shell-v67`)**:
  - Upgraded `analyzeBatteryTrend()` to measure the general **voltage slope (`bv`, in mV/hr)** instead of percentage (`bp`), so discharge detection keeps working even below `3.30 V` (`0%`).
  - Replaced the `Wall Input (D35)` tile with **Power Input (5V / Slope)** showing `5.0V` when charging/full, `0.0V` when discharging, or `Hold` when flat, along with live `mV/hr` slope in both the tile and header pill.

## v3.31.1 (Hotfix — `c3_node.ino` v2.4.1 `#11` Compile Fix)
- **ESP32-C3 (`c3_node.ino` v2.4.1 `#11`)**: Fixed two undeclared identifier compile errors (`espNowReady` -> `WiFi.setSleep(false)` and `httpOtaMsg` -> `httpOtaError`).

## v3.31.0 (ESP32-C3 0.96" I2C SSD1306 OLED Web Controller — C3 v2.4.0 #10)
- **ESP32-C3 Super Mini (`c3_node.ino` v2.4.0 `#10`)**:
  - Built-in zero-library 0.96" 128×64 I2C SSD1306 OLED driver (`Wire.h` only, 5×7 scalable font, ~3 KB flash — fits easily in the 1.25 MB default OTA slot).
  - New **`/oled`** web page (also linked in the Dashboard's ESP32-C3 Super Mini card): type any words to scroll smoothly **right-to-left**, adjust **text size (`1x` / 8px to `6x` / 48px)**, pick scroll speed (Slow / Normal / Fast / Turbo) or Static Centered mode, adjust brightness/invert/power, and configure I2C SDA/SCL pins (defaults to **SDA = GPIO 6, SCL = GPIO 7**, auto-detects `0x3C` / `0x3D`), all persisted in NVS.

## v3.30.2 (Hotfix — `userZoomedYMap` Map vs. WeakMap)
- **Dashboard (`charts.js`)**: Changed `userZoomedYMap` from `new WeakMap()` to `new Map()` so `userZoomedYMap.clear()` works in `applyRangeSelection()` and `resetView()` (fixing `Fetch failed: userZoomedYMap.clear is not a function`). Firmware files unchanged.

## v3.30.1 (Final A-to-Z Audit Polish Sweep — Hub #40, Full PWA & Icons)
- **ESP32 Hub (`room_logger.ino` v3.30.1 `#40`)**: Switched `/espnow-msg` from `HTTP_GET` to `HTTP_POST` (along with the `/espnow` page JS).
- **Dashboard JS (`analytics.js`, `recovery.js`, `chaos.js`, `charts.js`, `cloud.js`, `deploy.js`)**: Rewired `computeAllSevenMetrics()` to reuse `aggregateDaily()`, replaced hardcoded dark-mode SVG fills with CSS variables, expanded diagnostics export with `dataLossLedger`/`chaosMetrics`/`c3Status`/`dailyBriefHistory`, returned `null` MAE when `nComp === 0` and replaced `#c084fc` with `var(--accent)`, split `userZoomedY` into a per-chart `WeakMap` with `0.02 V` sensitivity on Battery Voltage, skipped `hwEventsOverlayPlugin` on battery charts, refreshed Hero Gauge & Chaos charts on `applyTheme()`, added `c3OtaUrl` to `PROCESS_SPECS`, checked `res.ok` in `cancelQueuedCmd()`, removed `_legacyHubRelayUnused`, and bumped Actions API `per_page=30`.
- **CSS & PWA (`themes.css`, `sw.js`, icons)**: Merged duplicate `[data-theme="atelier"] select` selector, added Kinetic parity rules (`.status-pill.info`, `.wifi-item`, `.anomaly-banner`), bumped SW cache to `room-logger-shell-v63`, and bundled all 5 PWA icon PNGs (`icon-192.png`, `icon-512.png`, `icon-maskable-512.png`, `apple-touch-icon.png`, `favicon-48.png`) so Service Worker precaching never 404s.

## v3.30.0 (Complete A-to-Z Audit Closure — Hub #39, C3 v2.3.0 #9, Full PWA & CI/CD Hardening)
- **ESP32 Hub (`room_logger.ino` v3.30.0 `#39`)**:
  - Atomic `.sending` spool rotation for `syncLossLedgerToFirebase()` and `syncHwEventsToFirebase()` (eliminates TOCTOU event loss), atomic `LittleFS.rename()` in `uploadUnindexedSessionsToFirebase()`, `fsMutex` guard on `saveWifiNetworksToDisk()`, and heap-allocated `std::vector<String>` in `logHwEvent()` (protecting FreeRTOS stack).
  - Deferred boot-time RTC fault logging until after LittleFS mount, scanned existing buckets + atomic `.tmp` rename in `dailyRing` / `hourlyRing`, escaped `cause` with `jsonEscape()`, closed SSE under `tlsMutex` in `pollAndHandleFirebaseCommand()`, deinited/re-inited ESP-NOW across `WIFI_OFF`/`WIFI_STA` transitions, and hardened `/espnow-ota` and `performC3OtaFromUrl()`.
- **ESP32-C3 Super Mini (`c3_node.ino` v2.3.0 `#9`)**:
  - Added Digest HTTP authentication (`ensureAuth()`) to all admin & API routes, protected GPIO 9 (`BOOT`) and UART0 GPIO 20/21 in `applyAllPinsTest()`, switched `connectToSavedWifi()` to scan visible SSIDs first (avoiding 140s offline freezes), sanitized NVS Wi-Fi fields with `putString()` return checks, required gateway with static IP and enforced max-20 Wi-Fi cap, disabled modem sleep when ESP-NOW is active, and updated boot OTA status & partition copy.
- **Dashboard PWA (`analytics.js`, `recovery.js`, `chaos.js`, `charts.js`, `cloud.js`, `deploy.js`, `data.js`, `ui.js`)**:
  - `analytics.js`: Namespaced `FROZEN_DAILY_LS` per Firebase host, preferred fresher live snapshots, merged cloud brief history before PUT, and converted ESP32 UTC `hourly48h` buckets to local time for Gemini Daily Brief.
  - `recovery.js` & `chaos.js`: Shifted UTC `hourlyTemplate24h` into local bins, validated DP path length, persisted reclassified `lost_forever -> rtc_failure` rows, fixed 7-day Cleanup Advisor `cmdQueue` timestamps + individual `/hwEvents/<key>` deletes, expanded false-RTC filter, removed unconditional boot `metrics.json` PUT, fixed Chaos chunk/hole budget math, and added collision-free run IDs + `res.ok` checks.
  - `charts.js` & `cloud.js`: Recomputed `staleFromPriorBoot` without infinite inflation, fixed `applyRangeSelection()` short-history math and `formatHoursRemaining()` `"2d 24h"` edge case, refreshed C3/hwEvents/Chaos on `#fb-host` change, fixed `cloudSyncFirebaseToEsp()` auth-token ordering (`3.23`), prevented `verifyProcessByState()` premature completion (`3.24`), masked secrets in `exportCmdHistory()` (`3.25`), and stopped 45s `renderCloudPanelsIfChanged()` DOM thrashing.
  - `deploy.js`, `data.js`, `ui.js`: Guarded `crypto.subtle` on HTTP LAN, removed dual-path C3 OTA `/cmdQueue` race, used `vj.version` in Hub OTA payload, updated battery charts on gap-shading toggle, preserved battery fields (`bv/bp/wv/chg`) in Anomaly Vault restore, HTML-escaped `runBtnJob()` messages without unhandled rejections, resized battery charts on Graphs view, and expanded FAB refresh + theme-aware Hero Gauge ticks.
- **CSS, SW & GitHub Actions (`base.css`, `themes.css`, `sw.js`, `build.yml`, `build-c3.yml`)**:
  - Exempted `.btn-spin` from `prefers-reduced-motion` freeze, added `.chart-readout` and WCAG AA Atelier light-mode battery contrast overrides, fixed `sw.js` `ignoreSearch` cache poisoning (`shell-v62`), grepped `FW_VERSION`/`FW_BUILD` before `git reset --hard`, skipped Auto-OTA when binary SHA256 is unchanged, added push-rebase retry loops, and eliminated dual-path `/cmdQueue` writes in `build-c3.yml`.

## v3.29.0 (Full System Audit Hardening — Hub #38, C3 v2.2.0 #8, PWA & CI/CD)
- **ESP32 Hub (`room_logger.ino` v3.29.0 #38)**:
  - **Power & Brownout Safety**: Restored `NORMAL_CPU_MHZ = 160`, enforced the 11 dBm TX cap on `consecBrownouts >= 1` or `brownoutSurvivalMode`, persisted `consecBrownouts` cleanly on brownout resets, and re-initialized ESP-NOW when leaving `POWER_HIGH`.
  - **Sensor, RTC & Queue Integrity**: Restored GPIO 26 (`DHT_PWR_PIN`) power-up and 150ms bus release before `dht.begin()`, marked `ntpSyncedThisBoot = true` on NTP sync, prevented `uploadUnindexedSessionsToFirebase()` from duplicating indexed queue entries, protected `queueReading()` and `/filesystem/format` with `fsMutex`, set `otaInProgress = true` before pre-OTA queue drain, kept `401/403/429` Firebase errors retryable (dropping only `400`), rejected all-zero DS1302 reads, and raised the battery valid floor from `0.50V` to `2.00V`.
  - **Stability & Telemetry**: Switched ESP-NOW RX critical sections to `portMUX_TYPE`, changed `runEspChaosTest()` timestamps from `float` to `double`, aborted `formatFs`/`c3OtaUrl` when Firebase command DELETE fails, and exposed top-level `uptimeSec` in `/status.json`.
- **ESP32-C3 Super Mini (`c3_node.ino` v2.2.0 #8)**:
  - **Dual-TLS & Loop Hardening**: Eliminated nested Firebase TLS connections during GitHub HTTPS OTA (avoiding OOM/TLS contention), updated `lastFbPublishMs` before publish so unreachable Firebase never stalls `loop()`, switched ESP-NOW RX locking to `portMUX_TYPE`, and added `Update.abort()` on upload write failure.
  - **Hardware & Portal Fixes**: Protected GPIO 9 (`BOOT` strap pin) with `INPUT_PULLUP` during 3.3V pin tests, stopped rendering plaintext `currentFirebaseAuth` in `/firebase` HTML (blank submit keeps saved secret), validated `/wifi/remove` index input, replaced dead `c3mini.local` mDNS metadata with `ghBranch`, escaped control chars in `jsonEsc()`, and fixed the offline local-IP link on `/`.
- **Dashboard PWA (`analytics.js`, `recovery.js`, `charts.js`, `cloud.js`, `deploy.js`, `data.js`, `index.html`, `base.css`, `themes.css`, `sw.js`)**:
  - **Runtime & AI Fixes**: Fixed `isEspOnlineForAnalytics` ReferenceError, updated Gemini fallback models to `gemini-2.5-flash-lite` / `gemini-2.5-flash` / `gemini-2.0-flash`, fixed `chartTemp`/`chartHum` references in `recovery.js`, scaled gap thresholds dynamically via `getGapThresholdMs()`, preserved `recoveredFrom` and filtered null Firebase entries in `parseEntries()`, and preferred live battery voltage when online.
  - **C3 UI, Deployer & Styling**: Added a 30s grace window to `c3OtaPollTimer`, removed dead `/telemetry` and `c3mini.local` portal tiles, added `R"delim(...)delim"` raw string support to `checkCppBraces()`, fixed C3-only Actions polling, defined `--accent` and `.status-pill.info` across themes, fixed `#card-c3-mini` `is-expanded` and `.btn-ghost` classes, and added `firebasedatabase.app` to `sw.js` bypass.
- **CI/CD & Repo Hygiene (`.gitignore`, `build-c3.yml`)**: Ignored `c3_node/secrets.h` and `build_c3/`, added CRLF-safe version parsing, and added a 1,310,720-byte (1.25 MB) binary size warning in `build-c3.yml`.

## v3.28.1 (Slim C3 Binary v2.1.1 #7 — Fits 1.25 MB Default OTA Partition)
- **Slimmed `c3_node.ino` (`v2.1.1 #7`)**: Removed `LittleFS`, `ESPmDNS`, and `WiFiMulti` (storing saved Wi-Fi networks in NVS `Preferences` instead), shaving ~120–160 KB off `c3_latest.bin` so it fits comfortably inside ArduinoDroid's default 1.25 MB (`1,310,720`-byte) OTA slot while keeping 100% of direct Wi-Fi GitHub Auto-OTA, `/wifi`, `/update`, `/firebase`, Blue LED, 3.3V pin test, and ESP-NOW features.

## v3.28.0 (C3 Direct GitHub Cloud Auto-OTA v2.1.0 #6 + Dedicated Dashboard Section)
- **Autonomous Direct Wi-Fi GitHub Auto-OTA (`c3_node.ino` v2.1.0 #6)**: ESP32-C3 Super Mini now checks `firmware/c3_version.json` on GitHub directly over Wi-Fi (20s after boot + every 10 min) and polls `/c3Cmd.json` every 15s, downloading and flashing `firmware/c3_latest.bin` itself over HTTPS (~10s, no ESP Hub or open browser required) while reporting live `otaState`, `otaPct`, and `otaMsg` to `/c3Status.json`.
- **Dedicated `ESP32-C3 Super Mini` Dashboard Section (`index.html`, `cloud.js`)**: Standalone card showing live ONLINE/OFFLINE status, running vs. latest GitHub firmware version, real-time upload/flash progress bar, one-tap **Update C3 from GitHub (Direct Wi-Fi)** button, and direct links to every C3 admin page (`/`, `/wifi`, `/update`, `/firebase`, `c3mini.local`).

## v3.27.1 (FW Build 37 — Fix C3 ESP-NOW OTA Handshake)
- **Fix `PKT_OTA_BEGIN` ACK Sequence Mismatch (`room_logger.ino` Build 37)**: `espNowSendAndWait()` previously required `espNowAckSeq == totalLen` on `PKT_OTA_BEGIN`, while the C3 replies `PKT_ACK` with `seq = 0`, causing every ESP-NOW OTA to time out at `OTA_BEGIN`. Now accepts `seq == 0` or `seq == totalLen` so existing C3 `1.2.0#2` nodes upgrade over ESP-NOW cleanly.
- **Fix `c3OtaUrl` `isSlowCmd` & Live Status**: Added `c3OtaUrl` to `isSlowCmd` (preventing double `tlsMutex` release) and added a **Last C3 OTA** status row to `/espnow`.

## v3.27.0 (C3 Super Mini Standalone Portal v2.0.0 #5 + Dashboard C3 Links)
- **Shared `secrets.h` for ESP32-C3 (`build-c3.yml` + `c3_node.ino` v2.0.0 #5)**: Injects your existing GitHub `SECRETS_H` into `c3_node` during CI builds so the C3 inherits all saved Wi-Fi networks, static IP presets, and Firebase host/auth automatically.
- **Standalone C3 Local Website (`http://<c3-ip>/` & `http://c3mini.local/`)**:
  - `/` — Live status, persistent Blue LED toggle, and 3.3V multimeter pin tester (`GPIO 0–10, 20, 21`).
  - `/wifi` — View, add, and remove saved Wi-Fi networks (persisted in LittleFS).
  - `/update` — Direct `.bin` OTA upload (no ESP Hub needed) + Flash from HTTPS URL.
  - `/firebase` — Edit Firebase host/auth, device name, and CPU power preset (`Normal 160MHz` / `Low 80MHz`).
- **Firebase `/c3Status.json` + Dashboard App Integration (`cloud.js`, `index.html`)**: C3 publishes its live website URL, IP, SSID, RSSI, and firmware version to Firebase every 60s, displayed as clickable portal tiles inside the Dashboard's Local Device Portal card.

## v3.26.3 (Dashboard + C3 Build 4)
- **PWA-Side C3 Cloud Auto-OTA (`deploy.js`)**: One-Click Deployer now tracks `c3_node/c3_node.ino` and the `Build ESP32-C3 Super Mini firmware` workflow alongside the main Hub workflow, automatically queuing `action: "c3OtaUrl"` to Firebase `/cmdQueue` via your dashboard's Firebase connection (no GitHub Secrets required), plus a manual **Push Latest C3 Firmware (Cloud OTA)** button.
- **Hub Firmware Untouched**: `room_logger/room_logger.ino` stays at Build 36 so the Hub does not reboot while updating the C3.

## v3.26.2 (FW Build 36 / C3 Build 3)
- **ESP32-C3 Blue LED Toggle (`/espnow`)**: Added a persistent Blue LED ON/OFF button on `/espnow` that keeps the C3 Super Mini onboard blue LED (GPIO 8) glowing until turned off.
- **ESP32-C3 Multimeter Pin Tester (`/espnow` + `c3_node.ino` v1.3.0)**: Added **All Pins 3.3V (HIGH)** and **All Pins 0V (LOW)** buttons driving all 13 exposed C3 Super Mini GPIOs (`0–10, 20, 21`) to verify soldered header pins with a multimeter.

## v3.26.1 (FW Build 35)
- **Zero-Touch Cloud Auto-OTA for ESP32-C3 Super Mini**: Added `.github/workflows/build-c3.yml` to automatically compile `c3_node/c3_node.ino` on push, publish `firmware/c3_latest.bin`, and queue `action: "c3OtaUrl"` to Firebase `/cmdQueue`.
- **Hub HTTPS→ESP-NOW Streamer**: Added `performC3OtaFromUrl()` and `c3OtaUrl` cloud command handling in `room_logger/room_logger.ino` so your main ESP32 pulls the C3 `.bin` over HTTPS and streams it directly over ESP-NOW into the C3 Super Mini (with build-number duplicate guard).

## v3.26.0 (FW Build 34)
- **ESP-NOW Hub on Room Logger (`/espnow`)**: Upgraded the main ESP32 Room Logger into an ESP-NOW Hub on its active Wi-Fi channel (`peer.channel = 0`). Includes auto-discovery of your ESP32-C3 Super Mini, NVS MAC persistence, live Ping + RTT, two-way messaging, and browser-to-C3 `.bin` OTA firmware streaming over ESP-NOW (CRC-16 verified 224-byte chunks with ACK/retry).
- **ESP32-C3 Super Mini Receiver (`c3_node/c3_node.ino`)**: Added the companion auto-channel-sweeping ESP-NOW OTA receiver sketch (sweeps Wi-Fi channels 1–13 until it locks onto the Room Logger Hub automatically—no hardcoded MAC or channel required).

## v3.25.2 (FW Build 33)
- **Critical Graph Load Fix**: Fixed `ReferenceError: lastDeviceStatus is not defined` in `cloud.js` (`renderStatusUi`) and `charts.js` (`redrawChart`), which was aborting `fetchReadings()` before any chart could render; replaced with `lastFetchedStatus`.
- **Critical Battery Age Fix**: Fixed `ReferenceError: formatAge is not defined` in `updateBatteryKpis()`; now uses the dashboard's `timeAgo(...) + ' · ' + formatClock(...)` formatter.
- **UI & Mobile Layout Fix**: Fixed `.batt-kpis` horizontal overflow caused by `.stat { min-width: 140px }` inside the CSS grid, standardized the Battery & Power KPIs to a clean responsive 2×2 grid matching `.readings-top`, moved `#batt-chart-empty` out of absolute overlay so it never collides with chart titles, and added theme-matched readout bold colors for battery charts.

## v3.25.1 (FW Build 32)
- **Battery Charge Verification (Trend Watchdog)**: Continuously monitors the recent battery percentage trend even when D35 reports 5V or is not wired yet. If battery percentage drops over the observation window while marked as charging, the dashboard flags **Not Charging / Error** and switches the remaining-hours estimate to the live measured drain rate; if D35 is unwired and percentage rises steadily, it detects **Charging (by % trend)** automatically.

## v3.25.0 (FW Build 31)
- **Firmware (D34 & D35 ADC Sensing)**: Added 12-bit ADC1 sampling on `GPIO 34` (1S3P 3600 mAh Li-ion pack via 100 kΩ / 100 kΩ divider) and `GPIO 35` (5 V USB/wall adapter via 100 kΩ / 100 kΩ divider). Readings now store battery voltage (`bv`), battery percentage (`bp`), wall voltage (`wv`), and wall-power state (`chg`) in Firebase `/readings/<epoch>.json` and publish live battery telemetry in `/status.json`.
- **Dashboard (Battery & Power Section)**: Added a dedicated **Battery & Power** section under Graphs with live KPI tiles (Battery %, Voltage, Wall Power D35, and Estimated Hours Remaining) plus synchronized interactive **Battery Percentage** and **Battery Voltage** charts matching the weather graphs (zoom/pan, hover readout, Min/Avg/Max bar, offline gap shading, and theme support).
- **ESP32 Local Website**: Removed the `/telemetry` webpage, `/telemetry-data` & `/telemetry` HTTP routes, and all Telemetry navigation links from the on-device web portal.

## v3.24.8 (2026-12-07) — FW Build 30
- **Automatic Cloud OTA Push on Successful GitHub Build (`.github/workflows/build.yml` + `deploy.js` + `room_logger.ino`)**: Any push to `room_logger/room_logger.ino` that compiles and publishes `firmware/latest.bin` cleanly now automatically queues an `otaUrl` command into Firebase `/cmdQueue/` (both directly from GitHub Actions using `FIREBASE_HOST`/`SECRETS_H` and as a fallback from `deploy.js`). Online ESP32s flash within ~15s; offline ESP32s pick it up automatically on reconnect.
- **Duplicate Auto-OTA Guard (`room_logger.ino` Build 30)**: `otaUrl` now checks `targetBuild <= FW_BUILD` and skips duplicate flashes cleanly, preventing re-flash loops.

## v3.24.7 (2026-12-07) — FW Build 29
- **Un-Indexed Recovery — Hard Chain Authority & Zero Overlaps (`recovery.js`)**: Fixed a critical bug where single-boot diurnal guesses could outrank the ordered `bootSeq` chain solver, causing out-of-order boot teleports and overlapping sawtooth readings. Chain-solved placements are now strictly authoritative #1, sibling-overlapping secondary candidates are filtered out, window clustering no longer splits outages across clock-hour boundaries, brownout-storm `bootSeq` spikes are softly compressed so rapid resets don't steal outage slack, and manual placement warns on overlap with existing Firebase readings.
- **Firmware Build 29 (`room_logger.ino`)**: Keeps `lastKnownGoodEpoch` updated to the exact second in RAM (while throttling LittleFS flash writes to 2 min) and includes `flushIndex` + `bootDurationSec` in every `/unindexed/<nodeKey>.json` upload so the app always has guaranteed chronological spool order.

## v3.24.6 — Priority App Commands During Uploads & Persistent Button Spinners (FW Build #28)
- **App Commands Never Starve During Uploads (`room_logger.ino`)**: Added `cmdPollPriority` preemption so `drainQueue()` and background syncs immediately pause and hand over `tlsMutex` whenever `wifiMaintenanceTask` polls `/cmd.json` (now every **4s** when SSE is down, vs 15s) or `/cmdQueue.json` (every **15s**, vs 60s), with 8s TLS lock timeout.
- **Persistent Spinning Wheels & Button Confirmations (`ui.js`, `base.css`, `index.html`, `recovery.js`)**: Every refresh, sync, audit, chaos, and recovery button now shows a smooth spinning wheel while running (persisting across tab switches and card re-renders) and flashes an inline `✓` confirmation (or `✕` error) right on the button when done.

## v3.24.5 — Ordered Queue-Before-Unindexed Sync & Anchor Wait Guard (FW Build #27)
- **Wait for Real Readings Before Uploading `/unindexed` (`room_logger.ino`)**: Gates `uploadUnindexedSessionsToFirebase()` on `isIndexedQueueEmpty()` so 100% of queued timestamped readings (`/pending.txt`) land in Firebase *before* un-indexed chunks appear in the dashboard.
- **2× Faster Backlog Drain (`room_logger.ino`)**: Bumped `DRAIN_BATCH_SIZE` from `5` to `10` per cycle.
- **Queue-Drain Warning & Auto-Refresh (`recovery.js`, `cloud.js`)**: Displays a live banner and pauses `Approve All ≥90%` whenever `status.storage.pendingCount > 0`, and automatically re-solves un-indexed placements once the queue hits `0`.

## v3.24.4 — Brownout-Loop Survival Shield, Nerfed Wi-Fi TX & Accurate Data Loss Ledger (FW Build #26)
- **Brownout-Loop Survival Shield (`room_logger.ino`)**: Tracks consecutive `ESP_RST_BROWNOUT` resets in NVS (`cbrn`). On 2+ brownouts, skips Wi-Fi completely at boot (`WiFi.mode(WIFI_OFF)`), locks CPU to `80 MHz` (~30 mA draw), and immediately starts `sensorUploadTask` to record every reading to LittleFS offline. Gently probes Wi-Fi at `5 dBm` every 10–20 min to flush queued data without triggering boot-loops.
- **Permanently Nerfed Wi-Fi TX & CPU Cap**: Caps `POWER_NORMAL` Wi-Fi TX power from `19.5 dBm` (`WIFI_PS_NONE`) down to `11 dBm` (`WIFI_PS_MIN_MODEM`), `POWER_LOW` to `8.5 dBm`, `POWER_MEDIUM`/`HIGH` to `7 dBm`, and brownout recovery to `5 dBm` (`WIFI_PS_MAX_MODEM`). Caps `ScopedCpuBoost` at `160 MHz` normally and `80 MHz` during brownout protection.
- **Ledger Queue & False RTC Fix (`room_logger.ino`)**: `syncLossLedgerToFirebase()` now preserves remaining lines past the 40-line batch instead of deleting the file; consecutive `low_power` brownouts roll up into a single span with real `durationSec`; late `hw-i2c OK` RTC recovery while NTP is synced is no longer logged as `rtc_failure` data loss.
- **Accurate Deduplicated Hours Lost (`recovery.js`)**: Fixes forward-shifted `dl_dht_*` timestamps (`startEpoch = ep - downSec`), merges overlapping intervals across `low_power` + `dht_failure` + `lost_forever`, and ignores false `hw-i2c OK` RTC rows and intervals containing healthy readings.

## v3.24.2 (2026-12-03) — Hardened GitHub Actions ESP32 Build + Randomized Chaos Lab Slices (Dashboard + Workflow)
- **Fixed GitHub Actions `Install pinned ESP32 core & DHT libraries` Failures (`.github/workflows/build.yml`)**: Increased `arduino-cli` `network.connection_timeout` to `600s`, added a 3× retry loop with backoff around `core update-index`, `core install`, and `lib install`, and added `restore-keys` fallback to `actions/cache@v4`.
- **Randomized Browser Chaos Stress Tests (`chaos.js`)**: Every browser stress run now selects a random clean window from anywhere across loaded Firebase history (75–155 readings), randomizes chunk count (3–5), randomizes dropped-data hole locations/sizes (18–32% removed), randomizes DHT22 recovery delay (95–205s), and tests both fully-blind and last-chunk-anchored outages.

## v3.24.1 (2026-12-03) — Reliable Diff-Only One-Click Repo Deployer with Auto-Retry (Dashboard-Only)
- **Fixed `Error: Failed to fetch` in One-Click Repo Deployer (`deploy.js`)**: Computes exact Git blob SHA-1 locally against the live repo tree (`GET /git/trees/<sha>?recursive=1`) to skip unchanged files (cutting uploads by ~60–80%), uploads changed blobs gently (2 at a time instead of 6 parallel bursts), and adds 3× automatic retry with exponential backoff on transient network / HTTP 429/5xx errors.
- **Firmware**: Includes `FW_VERSION "3.22.0"` / `FW_BUILD 25` (Chaos Lab).

## v3.24.0 (2026-12-03) — Chaos Lab: Cosmetic Fault Injection, Overlay Comparison Graphs & Prediction Accuracy Meter (Firmware `3.22.0` / Build `25` + Dashboard `3.24.0`)
- **ESP32 Low-Priority Chaos Engine (`room_logger.ino`, `FW_BUILD 25`)**: Mirrors the last 180 real indexed readings into a 2.16 KB static RAM ring (`chaosRing`) without ever touching real `/readings`, `/hwEvents`, or `/unindexed`. Runs cosmetic fault injection (`runEspChaosTest`) only when idle (free heap > 65 KB, zero pending backlog, not High Power Saving; auto-mode requires NTP synced or RTC valid ≥ 1 hour, max once every 6 hours), shaves wall-clock timestamps off chunks, drops 20–30% of points in multiple holes, injects `cosmetic: true` faults, runs ESP32's Proportional `bootSeq` Chain predictor, and uploads ground-truth + predictions to `/chaosLab/runs/<id>.json`.
- **Fire-and-Forget Manual Trigger & Auto Toggle**: Added `runChaosTest` (start from web, close the app, and come back hours later to view saved results) and `setChaosAuto` cloud commands.
- **Chaos Lab Comparison Overlay Graphs & Accuracy Meter (`chaos.js`)**: Synchronized Temperature & Humidity Chart.js overlay graphs matching the main Graphs tab bit-by-bit (theme palettes, `IBM Plex Mono`, live hover/tap readout bars, crosshair, synchronized wheel/pinch/pan zoom + Reset Zoom) overlaying Original Ground Truth vs Cosmetic Predicted Placement + `COSMETIC TEST` fault markers, plus a persistent rolling **Algorithm Accuracy Meter** (`accuracy %`, `±s` timing error, `°C`/`%` curve MAE, pass rate).
- **Strict Real vs Cosmetic Separation**: Real faults in Hardware Faults & Data Loss Ledger are explicitly badged `REAL FAULT` / `REAL`, while synthetic Chaos Lab faults are isolated under `/chaosLab/` and badged `COSMETIC TEST`.

## v3.23.0 (2026-12-03) — Exact-Anchor Proportional `bootSeq` Chain, Accuracy % Scorer, Loss Ledger & One-Click Deploy Fixes (Dashboard-Only)
- **Proportional `bootSeq` Chain & `hwEvents` Anchor Engine (`recovery.js`)**: Preserves 100%-exact `exactBootEpoch` locks (never overwritten by DP), distributes crash-boot slack proportionally across `bootSeq` steps using full `lastRel` uptime (preserving DHT22 recovery delays), and corroborates boots against `hwEvents`.
- **Accuracy Percentage (`accuracyPct`) Factor & Batch Approve**: Scores every candidate 0–100% (`40% Time-Window Fit + 35% Boundary Continuity + 25% HW-Chain Proof`, `100%` for exact RTC/NTP locks) with green/amber/red badges and a one-click **Approve All ≥90%** button. Approving now automatically logs a permanent `recovered` entry to `/dataLossLedger`.
- **Data Loss & Recovery Ledger Fixes**: Detects pending `/unindexed` sessions covering an outage gap (so recorded offline data is no longer mislabeled `lost_forever`), matches `epoch=0` outage `hwEvents` by upload timestamp, resolves `epoch=0` DHT22 key collisions to preserve real `downtimeSec`, and auto-syncs unsaved records to Firebase `/dataLossLedger`.
- **One-Click Repo Deployer Fixes (`deploy.js`)**: Fixes stale GitHub Actions run display when `room_logger.ino` is unchanged (strict `head_sha` matching), syncs newer `/deployStatus.json` across reloads/devices, skips re-uploading unchanged `.github/workflows/build.yml` (avoiding PAT `workflow`-scope 403/422 errors), and adds `manifest.json` + version-consistency sanity checks.
- **Firmware untouched**: `room_logger/room_logger.ino` remains at `FW_VERSION "3.21.0"` / `FW_BUILD 24` (no ESP32 reflash needed).

## v3.18.2 (2026-12-01) — Watchdog Crash Fix (240 MHz Scoped CPU Boost) & Detailed Diagnostics JSON Export (Firmware `3.16.2` / Build `17` + Dashboard `3.18.2`)
- **Fixed `Task Watchdog` & `Int Watchdog` Reboots in Low/Medium Power Mode**: Added `ScopedCpuBoost` to temporarily run at 240 MHz during TLS handshakes (`fbSseOpen`, `publishStatusToFirebase`) and DHT22 bit-bang reads (`handleReadingCycle`), plus 50 ms `vTaskDelay` yields between sequential Firebase uploads so Core 0 `IDLE0` is never starved.
- **New `Download Detailed JSON` Button**: Exports a complete diagnostic snapshot (`/status.json`, `/hwEvents.json`, `/unindexed.json`, `/analytics.json`, `/climateRollup.json`, `/hourly48h.json`, `/perfStats.json`, `/processTimings.json`) into a timestamped `.json` file from **Graphs → Hardware Faults & Recovery**.

## v3.17.6 (2026-11-29) — Fixed ESP32 Core 3.x Bit-Bang SDA Read + Step-by-Step RTC Recovery Diagnostics (Firmware-Only `3.15.3` / Build `13`)
- **Fixed `bbWriteByte`/`bbReadByte` on ESP32 Core 3.x**: Explicitly switches `RTC_SDA_PIN` to `INPUT_PULLUP` when reading ACK and data bits so software bit-bang I2C reads the true SDA bus level instead of an output-only latch.
- **Transparent Recovery Diagnostics in Cloud Health**: `rtcDiag` now reports every recovery step attempted (`bus-reset + hw 100/50/20k + sw-i2c` and the exact step like `addrW-NACK` / `reg00-NACK` / `addrR-NACK` or `auto-fixed via sw-i2c`), plus a clear hint when `0x68` is on the bus but rejecting register writes (TinyRTC VCC on 3.3V instead of 5V).

## v3.17.5 (2026-11-29) — Automatic DHT22 Latch-Up Bus Recovery & Optional GPIO26 Power-Cycle (Firmware-Only `3.15.2` / Build `12`)
- **Automatic DHT22 Recovery (`recoverDht22Bus`)**: When DHT22 goes stale/NaN, the ESP32 now releases `GPIO 27` high-Z, sends a 25 ms wake/abort LOW pulse, waits 2.5 s idle HIGH, re-runs `dht.begin()`, and immediately retries with an uncached forced read (`readTemperature(false, true)`).
- **Optional Hard Power-Cycle (`DHT_PWR_PIN = GPIO 26`)**: Drives `GPIO 26` HIGH at boot and cycles it LOW for 1.5 s → HIGH on consecutive failures—if you ever move the DHT22's VCC wire to `GPIO 26`, even deep silicon latch-ups recover automatically without touching the board.
- **Clean Soft-Reboot Bus Release**: Releases `GPIO 27` high-Z for 150 ms at boot before `dht.begin()` so dashboard reboots mimic a hardware reset.

## v3.17.4 (2026-11-29) — DS1307 Software Bit-Bang I2C Fallback (Firmware-Only `3.15.1` / Build `11`)
- **Fixed `I2C err 4 at 0x68` despite `bbAck=1` & `bus: 0x50,0x68`**: Added a 20 kHz hardware `Wire` tier plus automatic fallback to an open-drain ~25 kHz software bit-bang I2C driver (`bbReadRegs7` / `bbWriteRegs7`) across `rtcBegin()`, `rtcHasValidTime()`, `rtcGetEpoch()`, and `rtcSetEpoch()` whenever ESP32 Core 3.x's hardware `Wire` driver fails on TinyRTC DS1307 modules.
- **Dashboard untouched**: No dashboard files changed (remains `v3.17.3`).

## v3.17.3 (2026-11-28) — Scannable Side-by-Side Comparison Brief Format (Dashboard-Only)
- **Side-by-Side Comparison Bullets**: Updated the Gemini prompt to organize briefs into 4 crisp sections (**Right Now: Indoor vs Outdoor**, **48-Hour Pattern & Mold Risk**, **Weekly, Monthly & Local Outlook**, **What to Do Today**) with simultaneous indoor-vs-outdoor and 7d-vs-30d comparisons on the same line instead of dense paragraphs.
- **Rich Formatting**: Upgraded `formatAiBriefHtml()` and `themes.css` to render section headers, spaced comparison bullets, and XSS-safe `**bold**` key figures.
- **Firmware untouched**: `room_logger/room_logger.ino` remains at `FW_VERSION "3.15.0"` / `FW_BUILD 10`.

## v3.17.2 (2026-11-28) — Instant 0ms Saved Data Drawer & Tab Switching (Dashboard-Only)
- **Instant Stale-While-Revalidate Saved Data**: Opening **Saved Data** or switching between **Weekly & Monthly Rollup**, **Past Briefs**, and **Raw JSON** now renders immediately in 0 ms from RAM + `localStorage` (`rl_hourly_48h_cache_v1`, `rl_climate_rollup_v1`, `rl_gemini_brief_history_v1`) with zero blocking spinner.
- **Zero Network Calls on Tab Switch**: Background Firebase refresh runs silently at most once per 60 seconds and pre-warms on app boot.
- **Firmware untouched**: `room_logger/room_logger.ino` remains at `FW_VERSION "3.15.0"` / `FW_BUILD 10`.

## v3.17.1 (2026-11-28) — Fast Non-Blocking Brief & Saved Data Fix (Dashboard-Only)
- **Removed Open-Meteo & Geolocation Blocking from Refresh Brief**: `generateGeminiDailyBrief()` no longer waits on Open-Meteo HTTP calls or browser GPS prompts; it passes your raw `lat,lon` coordinates directly to Gemini and uses the ESP32's pre-built `/hourly48h.json` and `/climateRollup.json` immediately.
- **Strict Network Timeouts & Zero-Hang Saved Data**: Added `AbortController` timeouts (4s on Firebase cache reads, 18s on Gemini API) and `try/catch` + `Promise.allSettled` guards so neither **Refresh Brief** nor **Saved Data** can ever hang on "Loading..." or "Writing...".
- **Firmware untouched**: `room_logger/room_logger.ino` remains at `FW_VERSION "3.15.0"` / `FW_BUILD 10` (no ESP32 reflash needed).

## v3.17.0 (2026-11-28) — Tailored Per-Process Verification & Cloud-Learned ETA Predictor (Firmware `3.15.0` / Build `10` + Dashboard `3.17.0`)
- **Tailored Verification for All 19 Processes (`PROCESS_SPECS`)**: Custom step labels, custom timeouts, and real state-level verification per process (`refreshRollup` / `recomputeAnalytics` confirm order received + working without false timeout failures; `reboot` / `formatFs` verify uptime reset; `otaUrl` verifies new `fwBuild`; `setPowerMode`, Wi-Fi, battery/Wi-Fi trackers, and `setStartVoltage` verify live `/status.json` state directly).
- **ESP32 Immediate "Order Received" ACK (`FW_BUILD 10`)**: Extended `isSlowCmd` in `room_logger.ino` to cover `refreshRollup`, `recomputeAnalytics`, `formatFs`, and `setFirebaseConfig` so the ESP32 immediately confirms receipt before starting multi-second work.
- **Per-Process Cloud ETA Learning (`/processTimings.json`)**: Every completed process saves its actual runtime to Firebase `/processTimings/<action>.json` using an EWMA (`α = 0.35`) and displays live predictions on the stepper (`1.4s / ~3.1s`), on action buttons (`Sync on ESP32 (~X.Xs)`, `Refresh Brief (~X.Xs)`), and in a table inside **Saved Data**.

## v3.16.0 (2026-11-28) — Frozen Past-Day Incremental Cache & Adaptive ESP32 Sync ETA Predictor (Firmware `3.14.0` / Build `9` + Dashboard `3.16.0`)
- **Zero Redundant Recomputing**: Past completed calendar days are frozen in `localStorage` (`rl_frozen_daily_cache_v1`) once computed so `aggregateDaily()` skips already-computed days and only computes today's live readings (ESP32 already uses O(1) incremental ring sums). Also unified `{ temp, hum }` property handling in 48h & rollup builders.
- **Adaptive ESP32 Sync ETA (`/perfStats.json`)**: ESP32 (`FW_VERSION "3.14.0"`, `FW_BUILD 9`) records compute + HTTPS upload durations on every rollup sync using an EWMA (α = 0.35) stored in `/perfStats.json` (~320 bytes). The PWA shows the predicted time directly on **Sync on ESP32 (~X.Xs)** and displays the compute/upload breakdown inside **Saved Data**.

## v3.15.0 (2026-11-28) — ESP32 48h Hourly Ring, `Sync on ESP32` Button, Saved Rollup & Brief History Viewer, Pre-OTA Cloud Sync & Clean (Firmware `3.13.0` / Build `8` + Dashboard `3.15.0`)
- **ESP32 48-Hour Hourly Ring (`/hourly_48h.txt` → `/hourly48h.json`)**: ESP32 now maintains a compact ~2.2 KB 48-hour hourly ring buffer on LittleFS alongside `/daily_stats.txt` (~1.2 KB) and pushes `/hourly48h.json` + `/climateRollup.json` hourly.
- **New `Sync on ESP32` Button**: Directly tasks the ESP32 (`refreshRollup` cloud command) to compute and push `/analytics.json`, `/climateRollup.json`, and `/hourly48h.json` to Firebase.
- **New `Saved Data` Contemporary Viewer**: Expandable drawer right inside the Daily Room Brief card with 3 tabs — **Weekly & Monthly Rollup** (side-by-side 7d/30d cards + week-by-week table), **Past Briefs** (archived in Firebase `/dailyBriefHistory.json`, last 14 briefs), and **Raw JSON** inspector.
- **Pre-OTA Cloud Sync & Cleanup**: Before any OTA firmware flash starts in `performOtaFromUrl()`, the ESP32 drains all pending offline readings (`/pending.txt`) and pushes `/analytics.json`, `/climateRollup.json`, and `/hourly48h.json` to Firebase, then cleans temporary LittleFS files.

## v3.14.0 (2026-11-28) — Hourly Weekly/Monthly Firebase Rollup (`/climateRollup.json`) + Gemini Context (Firmware `3.12.0` / Build `7` + Dashboard `3.14.0`)
- **Pre-Compiled Low-Res Weekly & Monthly Rollup (`/climateRollup.json`)**: Stores compact 7-day (`weekly`), 30-day (`monthly`), week-by-week (`weeklyBuckets`), and 30-day daily (`daily30d`) summaries (temp, RH, AH, Enthalpy, Feels Like, comfort %, mold-risk days, volatility) in Firebase so Gemini briefs have instant multi-week context without scanning raw logs.
- **Hourly Auto-Sync (ESP32 Online / PWA Fallback)**: ESP32 (`FW_VERSION "3.12.0"`, `FW_BUILD 7`) publishes `/climateRollup.json` once every hour while online; when the ESP32 is offline (or hasn't updated in >1h), any open PWA automatically computes and syncs `/climateRollup.json` on an hourly cadence.
- **Gemini Integration**: Daily Room Brief now receives `weeklyAndMonthlyRollup` alongside the 48-hour high-res indoor curve and live outdoor weather/AQI.

## v3.13.2 (2026-11-28) — 48-Hour Room Context, Live Outdoor Weather/AQI Comparison & Deeper AI Brief (Dashboard-Only)
- **Full 48-Hour (2-Day) Indoor Context**: Gemini now receives hourly buckets across the last 48 hours plus a day-by-day Yesterday vs Today breakdown (min/avg/max temp & humidity, swings, Feels Like, AH, Enthalpy, comfort compliance %, outside-comfort reasons, and mold-risk hours >60% / >65% RH).
- **Live Outdoor Weather & Air Quality Comparison**: Automatically uses your `lat,lon` from the Graphs tab (or browser geolocation) to pull live + 48h outdoor weather from Open-Meteo Forecast and live PM2.5/PM10/US-AQI from Open-Meteo Air Quality, computing exact indoor-vs-outdoor temperature, humidity, absolute humidity, and enthalpy deltas.
- **Richer Multi-Paragraph Briefing**: Expanded prompt and `maxOutputTokens` (400 → 900) so Gemini generates two full paragraphs (48h room story + indoor-vs-outdoor/seasonal/anomaly analysis) plus 3–4 concrete action tips.
- **Firmware untouched**: `room_logger/room_logger.ino` remains at `FW_VERSION "3.11.0"` / `FW_BUILD 6` (no ESP32 reflash needed).

## v3.13.1 (2026-11-28) — Gemini 3.5 Flash-Lite Migration & Auto-Fallback (Dashboard-Only)
- **Fixed HTTP 404 on retired `gemini-2.5-flash`**: Migrated Daily Room Brief to `gemini-3.5-flash-lite` with automatic 404 fallback through `gemini-3.8-flash` and `gemini-3.1-flash-lite`, plus dynamic `/v1beta/models` auto-discovery if all defaults are ever retired.
- **Fixed Gemini 3.x breaking API change**: Removed unsupported `temperature` sampling parameter from `generationConfig` and filtered out `thought: true` parts when extracting response text.
- **Dynamic Model Badge**: Remembers the active working model in `localStorage` (`rl_gemini_model_v1`) and displays it on the Daily Room Brief pill.
- **Firmware untouched**: `room_logger/room_logger.ino` remains at `FW_VERSION "3.11.0"` / `FW_BUILD 6` (no ESP32 reflash needed).

# Room Logger Firmware Changelog

## Stability & Bug Fixes

* **Fixed DHCP IP reset in `onNetworkConnected()`**: Stopped calling `WiFi.config(0,0,0,0)` on every normal DHCP connection (which wiped the active IP lease right before `MDNS.begin()` and `publishStatusToFirebase()`). It now resets to DHCP only when leaving a network that had a static IP applied, and waits briefly for a valid lease.

* **Fixed 10-second WiFi disconnect loop in `wifiMaintenanceTask()`**: Added a `lastZombieReconnectMs` cooldown so the zombie-connection watchdog waits a full 3-interval window after forcing a reconnect instead of disconnecting every 10 seconds.

* **Serialized concurrent TLS/HTTPS calls (`tlsMutex`) & added timeouts**: Prevented multiple tasks from running `WiFiClientSecure` handshakes simultaneously (avoiding \~40–50 KB per-session mbedTLS heap exhaustion), added 10-second connect/read timeouts, and bumped Core 0 task stacks from 8 KB to 10 KB.

* **Fixed cross-core data races**: Added `wifiNetworksMutex` around `wifiNetworks` vector access, `i2cMutex` around DS1307 `Wire` transactions, and guarded `lastConnectedSSID` updates under `wifiMutex` (with a `forceWifiSetupReset` fallback).

* **Fixed Core 1 watchdog starvation & auth lockout rollover**: Added `delay(1)` at the end of `loop()` so IDLE1 is never starved, fixed `otaLockedOut()` to use rollover-safe `millis()` subtraction, and escaped `WiFi.SSID()` in `publishStatusToFirebase()`.

## Removed Features

* **Study time recorder / Ledger sync**: Removed `SUBJECT_NAMES`, `SessionState` button state machine, `SESSION_LOG_FILE`, `eventLogMutex`, `logEvent()`, `recoverStateFromLog()`, `sendLedgerEvents()`, `ledgerUploadTask`, `/sync-code` routes and HTML page, Ledger health card, and Ledger preset/toggle fields.

* **Browser terminal logger (`/terminal`)**: Removed `TeeLog`, `#define Serial terminalLog`, the 200-line RAM ring buffer, `terminalLogMutex`, `WORKER_URL`, `/terminal` routes and HTML page, and terminal NVS settings. USB Serial (`Serial.begin(115200)`) now talks directly to the hardware UART with zero overhead.

* **Legacy power-saving & preset system**: Removed `/power-presets` (20-preset LittleFS manager), `powerPresetsMutex`, manual per-subsystem checkboxes, 5-second LED entry/exit flicker (`serviceLed()`), 5-second post-exit button lockout, and 20-second boot WiFi-off probe.

## New 3-Tier Power Saving System (`/power-saving`)

Replaced the old manual preset/toggle system with four hardware-backed profiles selectable from `/power-saving` (persisted in NVS and reported in `/health` and Firebase `status.json`), with Bluetooth explicitly disabled via `btStop()`:

| Mode | CPU Clock | WiFi Radio & Sleep | TX Power | Sensor Read | Backlog Drain | Status LED | Web UI Reachability | 
| ----- | ----- | ----- | ----- | ----- | ----- | ----- | ----- | 
| **Normal (Off)** | 240 MHz | `WIFI_PS_NONE` | 19.5 dBm | 60 s | 3 s | On | Always (fastest) | 
| **Low Power Saving** | 80 MHz | `WIFI_PS_MIN_MODEM` | 15 dBm | 2 min | 10 s | Off | Always (fast) | 
| **Medium Power Saving** | 80 MHz | `WIFI_PS_MAX_MODEM` | 11 dBm | 5 min | 30 s | Off | Always (slightly higher latency) | 
| **High Power Saving** | 80 MHz | Duty-cycled (`WIFI_OFF` 30 min, wakes 60 s w/ `WIFI_PS_MAX_MODEM`) | 11 dBm | 10 min (queued locally) | 3 s during wake | Off | During 60 s wake windows & 60 s on boot, or press BOOT button to exit immediately | 

## Kept Features

* All remaining admin web pages: `/`, `/wifi`, `/firebase`, `/credentials`, `/power-saving`, and `/health`.

* Auto-joining open WiFi fallback (`connectToAnyOpenNetwork()`) and its `/wifi` toggle.

* DS1307 I2C RTC time sync + NTP drift calibration, LittleFS mount safety + `/filesystem/format`, and offline reading queue (`/pending.txt`).

* Physical BOOT button: single click exits any power-saving mode back to Normal; 1-second hold (or triple-click) in Normal mode enters High Power Saving.