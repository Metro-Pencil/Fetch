/* VERSION RULE: Bump the app version by +1 (e.g. 4.0.1 -> 4.0.2 across app-version.json, ui.js, index.html, sw.js, build.gradle.kts) on EVERY edit, even a single line or word change. */
/* ============================================================================
 * master.js — Master Key Vault & Device Access Control for Room Logger (v4.0.0)
 *
 * Ported from Keepsake's Master Account & Device Access architecture and
 * tailored to Room Logger's Firebase RTDB + multi-key setup:
 *   - Eliminates manually re-entering 4-5 keys & IDs across new logins/devices
 *     (Firebase RTDB host & secret, Gemini API key & model, GitHub repo/branch/
 *     PAT, Firmware repo/path/token, location coordinates & app preferences).
 *   - Every browser/APK install generates its own non-extractable RSA-OAEP
 *     device identity in IndexedDB and registers under /masterVault/devices.
 *   - Master account uses ECDSA P-256 + PBKDF2-SHA256 (600k iter) + AES-256-GCM
 *     stored in Firebase RTDB (/masterVault/_master).
 *   - A Master device can:
 *       1. Log in on any new device with 1 Master Password -> auto-decrypts
 *          and fills ALL keys, IDs, and coordinates automatically.
 *       2. Approve another device from Manage Devices -> end-to-end encrypts
 *          ALL keys (and optionally Master access) directly to that device's
 *          RSA-OAEP public key in /masterVault/inbox/<deviceId>.
 *       3. Export/Import a single encrypted Master Setup Key (RLMK1....) for
 *          bootstrapping even if Firebase rules block unauthenticated reads.
 *       4. Sign out & wipe keys, Block, Allow, or Forget any device, change
 *          the master password, or replace the master key.
 * ============================================================================ */
(function (root) {
  'use strict';

  const enc = new TextEncoder();
  const dec = new TextDecoder();

  const PW_ITER = 600000;
  const PW_MIN = 8;
  const POLL_MS = 60000;
  const LS_STATE = 'rl_master_state_v1';
  const DB_NAME = 'rl-master-device';

  // All keys, credentials, IDs, and coordinates managed by the Master Key Vault
  const KEY_SPEC = [
    { id: 'fbHost',        ls: 'roomlogger_fb-host',       dom: 'fb-host',         label: 'Firebase RTDB Host' },
    { id: 'fbAuth',        ls: 'rl_fb_auth_secret',        dom: 'fb-auth-secret',  label: 'Firebase RTDB Secret', secret: true },
    { id: 'geminiKey',     ls: 'rl_gemini_api_key_v1',     dom: 'gemini-api-key',    label: 'Gemini API Key', secret: true },
    { id: 'geminiModel',   ls: 'rl_gemini_model_v1',       dom: null,              label: 'Gemini Model' },
    { id: 'ghRepo',        ls: 'rl_gh_repo_v1',            dom: 'gh-repo-input',   label: 'GitHub Repo' },
    { id: 'ghBranch',      ls: 'rl_gh_branch_v1',          dom: 'gh-branch-input', label: 'GitHub Branch' },
    { id: 'ghPat',         ls: 'rl_gh_pat_v1',             dom: 'gh-pat-input',    label: 'GitHub PAT', secret: true },
    { id: 'ghFwRepo',      ls: 'roomlogger_gh-fw-repo',    dom: 'gh-fw-repo',      label: 'Firmware Repo' },
    { id: 'ghFwPath',      ls: 'roomlogger_gh-fw-path',    dom: 'gh-fw-path',      label: 'Firmware Path' },
    { id: 'ghFwToken',     ls: 'roomlogger_gh-fw-token',   dom: 'gh-fw-token',     label: 'Firmware GitHub Token', secret: true },
    { id: 'weatherLoc',    ls: 'roomlogger_weather-loc',   dom: 'weather-loc',     label: 'Location Coordinates' },
    { id: 'rangeSelect',   ls: 'roomlogger_range-select',  dom: 'range-select',    label: 'Chart Range' },
    { id: 'refreshSecs',   ls: 'roomlogger_refresh-secs',  dom: 'refresh-secs',    label: 'Auto-Refresh Interval' },
    { id: 'packMah',       ls: 'rl_pack_mah',              dom: null,              label: 'Battery Pack mAh' },
    { id: 'theme',         ls: 'rl_theme',                 dom: null,              label: 'Theme' },
  ];

  const SECRET_LS_KEYS = KEY_SPEC.filter((k) => k.secret).map((k) => k.ls);

  /* ------------------------------------------------------------ small helpers */

  const now = () => Date.now();
  const subtle = () => root.crypto.subtle;
  function lsGet(k) { try { return root.localStorage.getItem(k) || ''; } catch (_) { return ''; } }
  function lsSet(k, v) { try { root.localStorage.setItem(k, v); } catch (_) {} }
  function lsDel(k) { try { root.localStorage.removeItem(k); } catch (_) {} }
  function getState() { try { return JSON.parse(lsGet(LS_STATE)) || {}; } catch (_) { return {}; } }
  function setState(s) { lsSet(LS_STATE, JSON.stringify(s)); }
  function patchState(p) { const s = { ...getState(), ...p }; setState(s); return s; }

  function b64(bytes) {
    const u = new Uint8Array(bytes);
    let s = '';
    for (let i = 0; i < u.length; i += 0x8000) s += String.fromCharCode.apply(null, u.subarray(i, i + 0x8000));
    return btoa(s);
  }
  function unb64(s) {
    const bin = atob(s);
    const u = new Uint8Array(bin.length);
    for (let i = 0; i < bin.length; i++) u[i] = bin.charCodeAt(i);
    return u;
  }
  const b64url = (bytes) => b64(bytes).replace(/\+/g, '-').replace(/\//g, '_').replace(/=+$/, '');
  const unb64url = (s) => unb64(String(s).replace(/-/g, '+').replace(/_/g, '/') + '==='.slice((String(s).length + 3) % 4));
  function randomId() {
    return Array.from(root.crypto.getRandomValues(new Uint8Array(16)), (b) => b.toString(16).padStart(2, '0')).join('');
  }
  const shortId = (id) => (id || '').slice(0, 8).toUpperCase().replace(/(.{4})/, '$1-');
  const esc = (s) => String(s == null ? '' : s).replace(/[&<>"']/g, (c) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[c]));
  const fmt = (ts) => (ts ? new Date(ts).toLocaleString(undefined, { month: 'short', day: 'numeric', hour: 'numeric', minute: '2-digit' }) : '—');
  const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

  function toast(msg) {
    try {
      if (typeof root.showToast === 'function') { root.showToast(msg); return; }
    } catch (_) {}
    let el = document.getElementById('rl-master-toast');
    if (!el) {
      el = document.createElement('div');
      el.id = 'rl-master-toast';
      el.className = 'rl-master-toast';
      document.body.appendChild(el);
    }
    el.textContent = msg;
    el.classList.add('show');
    clearTimeout(el._t);
    el._t = setTimeout(() => el.classList.remove('show'), 3600);
  }

  /* --------------------------------------------------- IndexedDB device store */

  let kvInst = null;
  function idbKV() {
    let dbp = null;
    const db = () => dbp || (dbp = new Promise((res, rej) => {
      const r = root.indexedDB.open(DB_NAME, 1);
      r.onupgradeneeded = () => {
        if (!r.result.objectStoreNames.contains('kv')) r.result.createObjectStore('kv');
      };
      r.onsuccess = () => {
        const c = r.result;
        c.onversionchange = () => { c.close(); dbp = null; };
        c.onclose = () => { dbp = null; };
        res(c);
      };
      r.onerror = () => { dbp = null; rej(r.error); };
    }));
    const run = async (mode, fn) => {
      const d = await db();
      return new Promise((res, rej) => {
        const tx = d.transaction('kv', mode);
        const out = fn(tx.objectStore('kv'));
        tx.oncomplete = () => res(out && out.result !== undefined ? out.result : undefined);
        tx.onerror = () => rej(tx.error);
        tx.onabort = () => rej(tx.error);
      });
    };
    return {
      get: async (k) => { const v = await run('readonly', (s) => s.get(k)); return v === undefined ? null : v; },
      set: (k, v) => run('readwrite', (s) => s.put(v, k)),
      del: (k) => run('readwrite', (s) => s.delete(k)),
    };
  }
  const store = () => kvInst || (kvInst = idbKV());

  /* ----------------------------------------------------------- Web Crypto API */

  const RSA = { name: 'RSA-OAEP', modulusLength: 2048, publicExponent: new Uint8Array([1, 0, 1]), hash: 'SHA-256' };
  const EC = { name: 'ECDSA', namedCurve: 'P-256' };
  const SIG = { name: 'ECDSA', hash: 'SHA-256' };

  async function signText(privateKey, text) {
    return b64(await subtle().sign(SIG, privateKey, enc.encode(text)));
  }
  const verifyCache = new Map();
  async function verifyText(pubJwk, text, sigB64) {
    try {
      if (!pubJwk || !sigB64) return false;
      const k = JSON.stringify(pubJwk);
      if (!verifyCache.has(k)) verifyCache.set(k, await subtle().importKey('jwk', pubJwk, EC, false, ['verify']));
      return await subtle().verify(SIG, verifyCache.get(k), unb64(sigB64), enc.encode(text));
    } catch (_) { return false; }
  }

  function checkPassword(p) {
    if (typeof p !== 'string' || p.length < PW_MIN) {
      throw new Error('Master password needs at least ' + PW_MIN + ' characters.');
    }
    return p;
  }

  async function derivePwKey(password, salt, iter) {
    const base = await subtle().importKey('raw', enc.encode(String(password).normalize('NFC')), 'PBKDF2', false, ['deriveKey']);
    return subtle().deriveKey(
      { name: 'PBKDF2', salt, iterations: iter || PW_ITER, hash: 'SHA-256' },
      base,
      { name: 'AES-GCM', length: 256 },
      false,
      ['encrypt', 'decrypt']
    );
  }

  async function encryptWithPassword(bytes, password) {
    const salt = root.crypto.getRandomValues(new Uint8Array(16));
    const iv = root.crypto.getRandomValues(new Uint8Array(12));
    const k = await derivePwKey(password, salt, PW_ITER);
    const ct = await subtle().encrypt({ name: 'AES-GCM', iv }, k, bytes);
    return { alg: 'PBKDF2-SHA256/AES-256-GCM', iter: PW_ITER, salt: b64(salt), iv: b64(iv), ct: b64(ct) };
  }

  async function decryptWithPassword(blob, password) {
    try {
      const k = await derivePwKey(password, unb64(blob.salt), blob.iter || PW_ITER);
      const pt = await subtle().decrypt({ name: 'AES-GCM', iv: unb64(blob.iv) }, k, unb64(blob.ct));
      return new Uint8Array(pt);
    } catch (_) {
      throw new Error('Incorrect master password.');
    }
  }

  async function wrapPrivateKey(privateKey, password) {
    const raw = new Uint8Array(await subtle().exportKey('pkcs8', privateKey));
    return encryptWithPassword(raw, password);
  }

  async function unwrapPrivateKey(wrapped, password, extractable) {
    const raw = await decryptWithPassword(wrapped, password);
    return subtle().importKey('pkcs8', raw, EC, !!extractable, ['sign']);
  }

  async function makeMasterPair() {
    const pair = await subtle().generateKey(EC, true, ['sign', 'verify']);
    return { privateKey: pair.privateKey, pub: await subtle().exportKey('jwk', pair.publicKey) };
  }

  async function toNonExtractable(privateKey) {
    const raw = await subtle().exportKey('pkcs8', privateKey);
    return subtle().importKey('pkcs8', raw, EC, false, ['sign']);
  }

  async function keyMatches(privateKey, pubJwk) {
    try { return await verifyText(pubJwk, 'rl-master-check', await signText(privateKey, 'rl-master-check')); }
    catch (_) { return false; }
  }

  // Hybrid E2E encryption to a target device's RSA-OAEP public key
  async function encryptForDevice(targetPubJwk, obj) {
    const pubKey = await subtle().importKey('jwk', targetPubJwk, RSA, false, ['encrypt']);
    const aesKey = await subtle().generateKey({ name: 'AES-GCM', length: 256 }, true, ['encrypt', 'decrypt']);
    const rawAes = await subtle().exportKey('raw', aesKey);
    const iv = root.crypto.getRandomValues(new Uint8Array(12));
    const ct = await subtle().encrypt({ name: 'AES-GCM', iv }, aesKey, enc.encode(JSON.stringify(obj)));
    const ek = await subtle().encrypt({ name: 'RSA-OAEP' }, pubKey, rawAes);
    return { ek: b64(ek), iv: b64(iv), ct: b64(ct) };
  }

  async function decryptForThisDevice(me, payload) {
    const rawAes = await subtle().decrypt({ name: 'RSA-OAEP' }, me.privateKey, unb64(payload.ek));
    const aesKey = await subtle().importKey('raw', rawAes, { name: 'AES-GCM', length: 256 }, false, ['decrypt']);
    const pt = await subtle().decrypt({ name: 'AES-GCM', iv: unb64(payload.iv) }, aesKey, unb64(payload.ct));
    return JSON.parse(dec.decode(pt));
  }

  const claimText = (id, at) => 'rl-master|1|' + id + '|' + at;
  const cmdText = (c) => ['rl-cmd', 1, c.id, c.action, c.wipe ? 1 : 0, c.at, c.by || ''].join('|');
  const grantText = (g) => ['rl-grant', 1, g.toId, g.role, g.at, g.by || '', g.payload.ek, g.payload.iv].join('|');

  /* --------------------------------------------------- Firebase RTDB storage */

  function getFbHost() {
    const el = document.getElementById('fb-host');
    const v = (el && el.value ? el.value.trim() : '') || lsGet('roomlogger_fb-host') || 'esp32-19dd8-default-rtdb.firebaseio.com';
    return v.replace(/^https?:\/\//, '').replace(/\/+$/, '');
  }

  function getFbAuth() {
    if (typeof root.getFbAuthSecret === 'function') return root.getFbAuthSecret();
    const el = document.getElementById('fb-auth-secret');
    return (el && el.value ? el.value.trim() : '') || lsGet('rl_fb_auth_secret') || '';
  }

  function rtdbUrl(path, includeAuth) {
    const host = getFbHost();
    if (!host) throw new Error('Firebase RTDB host is not configured.');
    let u = 'https://' + host + '/' + path.replace(/^\/+/, '') + '.json';
    const auth = includeAuth !== false ? getFbAuth() : '';
    if (auth) u += '?auth=' + encodeURIComponent(auth);
    return u;
  }

  async function fbGet(path) {
    const res = await fetch(rtdbUrl(path), { cache: 'no-store' });
    if (res.status === 401 || res.status === 403) {
      const err = new Error('Firebase requires your RTDB secret to read /masterVault. Use "Import Master Setup Key" on this device, or allow read on /masterVault in Firebase rules.');
      err.authError = true;
      throw err;
    }
    if (!res.ok) throw new Error('Firebase read failed (HTTP ' + res.status + ')');
    return res.json();
  }

  async function fbPut(path, data) {
    const res = await fetch(rtdbUrl(path), {
      method: 'PUT',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify(data),
    });
    if (res.status === 401 || res.status === 403) {
      const err = new Error('Firebase rejected write (HTTP ' + res.status + '). Enter your RTDB secret or update Firebase rules.');
      err.authError = true;
      throw err;
    }
    if (!res.ok) throw new Error('Firebase write failed (HTTP ' + res.status + ')');
    return res.json();
  }

  async function fbDelete(path) {
    const res = await fetch(rtdbUrl(path), { method: 'DELETE' });
    if (!res.ok && res.status !== 404) throw new Error('Firebase delete failed (HTTP ' + res.status + ')');
  }

  const readMaster = async () => {
    const m = await fbGet('masterVault/_master');
    return m && m.pub && m.pub.kty ? m : null;
  };
  const readDevice = (id) => fbGet('masterVault/devices/' + id);
  const writeDevice = (id, obj) => fbPut('masterVault/devices/' + id, obj);
  const readInbox = (id) => fbGet('masterVault/inbox/' + id);
  const writeInbox = (id, obj) => fbPut('masterVault/inbox/' + id, obj);

  /* --------------------------------------------------- Key Vault collection */

  function collectKeyBundle() {
    const keys = {};
    for (const item of KEY_SPEC) {
      let val = '';
      if (item.dom) {
        const el = document.getElementById(item.dom);
        if (el && el.value != null && String(el.value).trim() !== '') val = String(el.value).trim();
      }
      if (!val) val = lsGet(item.ls).trim();
      if (val) keys[item.id] = val;
    }
    return { v: 1, savedAt: now(), keys };
  }

  function countPopulatedKeys(bundle) {
    const k = (bundle && bundle.keys) || {};
    return Object.keys(k).filter((id) => !!k[id]).length;
  }

  function applyKeyBundle(bundle) {
    if (!bundle || !bundle.keys) return 0;
    const k = bundle.keys;
    let applied = 0;
    for (const item of KEY_SPEC) {
      const val = k[item.id];
      if (typeof val === 'string' && val.trim() !== '') {
        const clean = val.trim();
        lsSet(item.ls, clean);
        if (item.dom) {
          const el = document.getElementById(item.dom);
          if (el) el.value = clean;
        }
        applied++;
      }
    }
    // Notify Room Logger subsystems & Android native prefs / widgets immediately
    try { if (typeof root.saveFbAuthSecret === 'function') root.saveFbAuthSecret(); } catch (_) {}
    try { if (k.theme && typeof root.applyTheme === 'function') root.applyTheme(k.theme); } catch (_) {}
    try { if (typeof root.syncAndroidWidgets === 'function') root.syncAndroidWidgets(); } catch (_) {}
    try { if (typeof root.initDeployerUi === 'function') root.initDeployerUi(); } catch (_) {}
    try { if (typeof root.updateAiKeyUi === 'function') root.updateAiKeyUi(); } catch (_) {}
    try {
      if (root.AndroidBridge && typeof root.AndroidBridge.setNativeKv === 'function') {
        for (const item of KEY_SPEC) {
          if (k[item.id]) root.AndroidBridge.setNativeKv(item.ls, String(k[item.id]).trim());
        }
      }
    } catch (_) {}
    patchState({ lastVaultSync: now() });
    setTimeout(() => {
      try { if (typeof root.refresh === 'function') root.refresh(); } catch (_) {}
      try { if (typeof root.fetchWeather === 'function') root.fetchWeather(); } catch (_) {}
    }, 250);
    return applied;
  }

  function wipeLocalSecrets() {
    for (const lsKey of SECRET_LS_KEYS) {
      lsDel(lsKey);
      try {
        if (root.AndroidBridge && typeof root.AndroidBridge.removeNativeKv === 'function') {
          root.AndroidBridge.removeNativeKv(lsKey);
        }
      } catch (_) {}
    }
    for (const item of KEY_SPEC) {
      if (item.secret && item.dom) {
        const el = document.getElementById(item.dom);
        if (el) el.value = '';
      }
    }
    try { if (typeof root.saveFbAuthSecret === 'function') root.saveFbAuthSecret(); } catch (_) {}
  }

  /* --------------------------------------------------------- Device identity */

  function detectEnv() {
    const ua = (root.navigator && root.navigator.userAgent) || '';
    const isApk = !!(root.AndroidBridge && typeof root.AndroidBridge.isAndroidApp === 'function' && root.AndroidBridge.isAndroidApp());
    let browser = isApk ? 'Room Logger APK' : 'Browser';
    if (!isApk) {
      if (/Edg(?:e|A|iOS)?\//.test(ua)) browser = 'Edge';
      else if (/OPR\//.test(ua)) browser = 'Opera';
      else if (/SamsungBrowser\//.test(ua)) browser = 'Samsung Internet';
      else if (/(?:Firefox|FxiOS)\//.test(ua)) browser = 'Firefox';
      else if (/(?:Chrome|CriOS)\//.test(ua)) browser = 'Chrome';
      else if (/Safari\//.test(ua)) browser = 'Safari';
    }
    let os = 'Unknown OS';
    let m;
    if ((m = /Android ([\d.]+)/.exec(ua))) os = 'Android ' + m[1].split('.')[0];
    else if (/iPhone|iPad/.test(ua)) os = /iPad/.test(ua) ? 'iPadOS' : 'iOS';
    else if (/Windows NT/.test(ua)) os = 'Windows';
    else if (/Mac OS X/.test(ua)) os = 'macOS';
    else if (/CrOS/.test(ua)) os = 'ChromeOS';
    else if (/Linux/.test(ua)) os = 'Linux';

    const scr = root.screen || {};
    return {
      browser,
      os,
      isApk,
      display: isApk ? 'Android APK' : (root.matchMedia && root.matchMedia('(display-mode: standalone)').matches ? 'Installed PWA' : 'Browser tab'),
      screen: scr.width ? scr.width + '×' + scr.height : '',
      appVersion: root.APP_VERSION || '4.0.1',
      summary: browser + ' · ' + os,
    };
  }

  let idPromise = null;
  async function getIdentity(create) {
    let me = await store().get('identity');
    if (me || !create) return me;
    if (idPromise) return idPromise;
    idPromise = (async () => {
      const again = await store().get('identity');
      if (again) return again;
      const pair = await subtle().generateKey(RSA, false, ['encrypt', 'decrypt']);
      const env = detectEnv();
      const created = {
        id: randomId(),
        createdAt: now(),
        name: env.browser + ' on ' + env.os,
        privateKey: pair.privateKey,
        publicJwk: await subtle().exportKey('jwk', pair.publicKey),
      };
      await store().set('identity', created);
      return created;
    })().finally(() => { idPromise = null; });
    return idPromise;
  }

  async function myMasterKey(master) {
    if (!master) return null;
    const saved = await store().get('master');
    if (saved && saved.privateKey && await keyMatches(saved.privateKey, master.pub)) return saved.privateKey;
    return null;
  }

  async function registerSelf(master, masterKey) {
    const me = await getIdentity(true);
    const env = detectEnv();
    const existing = await readDevice(me.id).catch(() => null);
    const ts = now();
    const rec = {
      id: me.id,
      name: me.name,
      publicJwk: me.publicJwk,
      env,
      firstSeen: (existing && existing.firstSeen) || me.createdAt || ts,
      lastSeen: ts,
      logins: ((existing && existing.logins) || 0) + 1,
      vaultSyncedAt: getState().lastVaultSync || (existing && existing.vaultSyncedAt) || 0,
      keysCount: countPopulatedKeys(collectKeyBundle()),
    };
    if (master && masterKey && await keyMatches(masterKey, master.pub)) {
      rec.masterProofAt = ts;
      rec.masterProof = await signText(masterKey, claimText(me.id, ts));
    }
    await writeDevice(me.id, rec);
    return rec;
  }

  /* --------------------------------------------------- Master account actions */

  async function createMaster(password) {
    checkPassword(password);
    const me = await getIdentity(true);
    const existing = await readMaster();
    if (existing) throw new Error('A master account already exists. Use "Log in as Master" instead.');
    const pair = await makeMasterPair();
    const wrapped = await wrapPrivateKey(pair.privateKey, password);
    const bundle = collectKeyBundle();
    const vault = await encryptWithPassword(enc.encode(JSON.stringify(bundle)), password);
    const masterObj = {
      v: 1,
      pub: pair.pub,
      wrapped,
      vault,
      vaultKeysCount: countPopulatedKeys(bundle),
      createdBy: me.id,
      createdAt: now(),
      updatedAt: now(),
      gen: 1,
    };
    await fbPut('masterVault/_master', masterObj);
    const nonExt = await toNonExtractable(pair.privateKey);
    await store().set('master', { privateKey: nonExt, savedAt: now() });
    patchState({ masterSession: true, lock: null });
    await registerSelf(masterObj, nonExt);
    return masterObj;
  }

  async function loginMaster(password) {
    const me = await getIdentity(true);
    const master = await readMaster();
    if (!master) throw new Error('No master account exists yet.');
    const key = await unwrapPrivateKey(master.wrapped, password, false);
    if (!(await keyMatches(key, master.pub))) throw new Error('Password does not match this master account.');
    await store().set('master', { privateKey: key, savedAt: now() });
    patchState({ masterSession: true, lock: null });

    let imported = 0;
    if (master.vault && master.vault.ct) {
      const raw = await decryptWithPassword(master.vault, password);
      const bundle = JSON.parse(dec.decode(raw));
      imported = applyKeyBundle(bundle);
    }
    await registerSelf(master, key);
    return { imported };
  }

  async function logoutMaster() {
    await store().del('master');
    patchState({ masterSession: false });
    try {
      const master = await readMaster();
      await registerSelf(master, null);
    } catch (_) {}
  }

  async function saveVaultToCloud(password) {
    const master = await readMaster();
    if (!master) throw new Error('No master account exists yet.');
    const mk = await myMasterKey(master);
    if (!mk) throw new Error('Log in as Master first.');
    // Verify password against wrapped master key
    await unwrapPrivateKey(master.wrapped, password, false);
    const bundle = collectKeyBundle();
    const vault = await encryptWithPassword(enc.encode(JSON.stringify(bundle)), password);
    const updated = { ...master, vault, vaultKeysCount: countPopulatedKeys(bundle), updatedAt: now() };
    await fbPut('masterVault/_master', updated);
    patchState({ lastVaultSync: now() });
    await registerSelf(updated, mk);
    return countPopulatedKeys(bundle);
  }

  async function changeMasterPassword(currentPw, nextPw) {
    checkPassword(nextPw);
    const master = await readMaster();
    if (!master) throw new Error('No master account exists.');
    const key = await unwrapPrivateKey(master.wrapped, currentPw, true);
    const wrapped = await wrapPrivateKey(key, nextPw);
    let vault = master.vault;
    let vaultKeysCount = master.vaultKeysCount || 0;
    const bundle = collectKeyBundle();
    if (countPopulatedKeys(bundle) > 0) {
      vault = await encryptWithPassword(enc.encode(JSON.stringify(bundle)), nextPw);
      vaultKeysCount = countPopulatedKeys(bundle);
    } else if (master.vault && master.vault.ct) {
      const raw = await decryptWithPassword(master.vault, currentPw);
      vault = await encryptWithPassword(raw, nextPw);
    }
    await fbPut('masterVault/_master', { ...master, wrapped, vault, vaultKeysCount, updatedAt: now() });
  }

  async function replaceMasterKey(currentPw, nextPw) {
    const master = await readMaster();
    if (!master) throw new Error('No master account exists.');
    await unwrapPrivateKey(master.wrapped, currentPw, false);
    const usePw = nextPw ? checkPassword(nextPw) : currentPw;
    const pair = await makeMasterPair();
    const wrapped = await wrapPrivateKey(pair.privateKey, usePw);
    const bundle = collectKeyBundle();
    const vault = await encryptWithPassword(enc.encode(JSON.stringify(bundle)), usePw);
    const updated = {
      ...master,
      pub: pair.pub,
      wrapped,
      vault,
      vaultKeysCount: countPopulatedKeys(bundle),
      updatedAt: now(),
      gen: (master.gen || 1) + 1,
    };
    await fbPut('masterVault/_master', updated);
    const nonExt = await toNonExtractable(pair.privateKey);
    await store().set('master', { privateKey: nonExt, savedAt: now() });
    await registerSelf(updated, nonExt);
  }

  /* --------------------------------- E2E Grant Keys / Master to other devices */

  async function grantDeviceAccess(targetDevice, grantMaster, masterPassword) {
    const me = await getIdentity(true);
    const master = await readMaster();
    if (!master) throw new Error('No master account exists.');
    const mk = await myMasterKey(master);
    if (!mk) throw new Error('Log in as Master first.');
    if (!targetDevice || !targetDevice.publicJwk) throw new Error('Target device has no encryption key yet.');

    const bundle = collectKeyBundle();
    const secretPayload = { bundle, role: grantMaster ? 'master' : 'keys' };
    if (grantMaster) {
      const extractableKey = await unwrapPrivateKey(master.wrapped, masterPassword, true);
      const pkcs8 = new Uint8Array(await subtle().exportKey('pkcs8', extractableKey));
      secretPayload.masterPkcs8 = b64(pkcs8);
      secretPayload.masterGen = master.gen || 1;
    }

    const encrypted = await encryptForDevice(targetDevice.publicJwk, secretPayload);
    const grant = {
      toId: targetDevice.id,
      role: grantMaster ? 'master' : 'keys',
      at: now(),
      by: me.id,
      byName: me.name,
      keysCount: countPopulatedKeys(bundle),
      payload: encrypted,
    };
    grant.sig = await signText(mk, grantText(grant));

    const inbox = (await readInbox(targetDevice.id).catch(() => null)) || {};
    inbox.grant = grant;
    await writeInbox(targetDevice.id, inbox);
    return grant.keysCount;
  }

  async function sendCommand(targetId, action, wipe) {
    const me = await getIdentity(true);
    const master = await readMaster();
    const mk = await myMasterKey(master);
    if (!mk) throw new Error('Log in as Master first.');
    const cmd = { id: targetId, action, wipe: !!wipe, at: now(), by: me.id, byName: me.name };
    cmd.sig = await signText(mk, cmdText(cmd));
    const inbox = (await readInbox(targetId).catch(() => null)) || {};
    inbox.cmd = cmd;
    if (action === 'block' || action === 'terminate') delete inbox.grant;
    await writeInbox(targetId, inbox);
  }

  async function forgetDevice(targetId) {
    const master = await readMaster();
    const mk = await myMasterKey(master);
    if (!mk) throw new Error('Log in as Master first.');
    await fbDelete('masterVault/devices/' + targetId);
    await fbDelete('masterVault/inbox/' + targetId);
  }

  async function renameSelf(newName) {
    const me = await getIdentity(true);
    me.name = String(newName || '').trim().slice(0, 60) || me.name;
    await store().set('identity', me);
    try {
      const master = await readMaster();
      const mk = await myMasterKey(master);
      await registerSelf(master, mk);
    } catch (_) {}
    return me.name;
  }

  /* --------------------------- One-Click Encrypted Master Setup Key (RLMK1.) */

  async function exportSetupKey(password) {
    checkPassword(password);
    const bundle = collectKeyBundle();
    if (countPopulatedKeys(bundle) === 0) throw new Error('No keys are filled in on this device yet.');
    const blob = await encryptWithPassword(enc.encode(JSON.stringify(bundle)), password);
    return 'RLMK1.' + b64url(enc.encode(JSON.stringify(blob)));
  }

  async function importSetupKey(codeText, password) {
    const m = /^RLMK1\.([A-Za-z0-9_-]+)$/.exec(String(codeText || '').replace(/\s+/g, ''));
    if (!m) throw new Error('Invalid Master Setup Key (must start with RLMK1.).');
    const blob = JSON.parse(dec.decode(unb64url(m[1])));
    const raw = await decryptWithPassword(blob, password);
    const bundle = JSON.parse(dec.decode(raw));
    const count = applyKeyBundle(bundle);
    // Automatically log in as master if Firebase now reaches _master with the same password
    let masterLoggedIn = false;
    try {
      const master = await readMaster();
      if (master && master.wrapped) {
        const key = await unwrapPrivateKey(master.wrapped, password, false);
        if (await keyMatches(key, master.pub)) {
          await store().set('master', { privateKey: key, savedAt: now() });
          patchState({ masterSession: true, lock: null });
          await registerSelf(master, key);
          masterLoggedIn = true;
        }
      }
    } catch (_) {}
    return { count, masterLoggedIn };
  }

  /* ----------------------------------------- Background check-in & inbox poll */

  let pollTimer = null;
  let pollBusy = false;

  async function checkInboxAndSync(silent) {
    if (pollBusy) return null;
    pollBusy = true;
    try {
      const me = await getIdentity(true);
      const master = await readMaster();
      const mk = await myMasterKey(master);

      if (master && !mk && getState().masterSession) {
        // Master key was replaced on another device
        await store().del('master');
        patchState({ masterSession: false });
      }

      // Check our inbox for signed commands or E2E key grants
      const inbox = await readInbox(me.id).catch(() => null);
      if (inbox && master) {
        // 1. Check signed command (block / terminate / allow)
        if (inbox.cmd && inbox.cmd.id === me.id && await verifyText(master.pub, cmdText(inbox.cmd), inbox.cmd.sig)) {
          const st = getState();
          const lastHandled = st.lastCmdAt || 0;
          if (inbox.cmd.action === 'block') {
            if (inbox.cmd.wipe) wipeLocalSecrets();
            await store().del('master');
            patchState({ masterSession: false, lastCmdAt: inbox.cmd.at, lock: { kind: 'blocked', at: inbox.cmd.at, by: inbox.cmd.byName || '' } });
            showLockOverlay();
            return { status: 'blocked' };
          } else if (inbox.cmd.action === 'terminate' && inbox.cmd.at > lastHandled) {
            if (inbox.cmd.wipe) wipeLocalSecrets();
            await store().del('master');
            patchState({ masterSession: false, lastCmdAt: inbox.cmd.at, lock: { kind: 'terminated', at: inbox.cmd.at, by: inbox.cmd.byName || '' } });
            showLockOverlay();
            return { status: 'terminated' };
          } else if (inbox.cmd.action === 'allow' && st.lock) {
            patchState({ lock: null, lastCmdAt: inbox.cmd.at });
            closeOverlay('rl-ov-lock');
          }
        }

        // 2. Check signed E2E key / master grant from a Master device!
        if (inbox.grant && inbox.grant.toId === me.id && await verifyText(master.pub, grantText(inbox.grant), inbox.grant.sig)) {
          const st = getState();
          if (inbox.grant.at > (st.lastGrantAt || 0)) {
            try {
              const secretPayload = await decryptForThisDevice(me, inbox.grant.payload);
              const count = applyKeyBundle(secretPayload.bundle);
              let becameMaster = false;
              if (secretPayload.role === 'master' && secretPayload.masterPkcs8) {
                const importedKey = await subtle().importKey('pkcs8', unb64(secretPayload.masterPkcs8), EC, false, ['sign']);
                if (await keyMatches(importedKey, master.pub)) {
                  await store().set('master', { privateKey: importedKey, savedAt: now() });
                  patchState({ masterSession: true, lock: null });
                  becameMaster = true;
                }
              }
              patchState({ lastGrantAt: inbox.grant.at });
              // Consume the encrypted grant from inbox so it doesn't sit in RTDB
              try {
                const updatedInbox = { ...inbox };
                delete updatedInbox.grant;
                if (Object.keys(updatedInbox).length) await writeInbox(me.id, updatedInbox);
                else await fbDelete('masterVault/inbox/' + me.id);
              } catch (_) {}
              const newMk = await myMasterKey(master);
              await registerSelf(master, newMk);
              renderCard();
              toast(becameMaster
                ? 'Master access granted! Imported ' + count + ' keys & settings automatically.'
                : 'Imported ' + count + ' keys & settings from ' + (inbox.grant.byName || 'Master') + '.');
              return { status: 'granted', count, becameMaster };
            } catch (e) {
              if (!silent) toast('Could not decrypt key grant: ' + (e.message || e));
            }
          }
        }
      }

      await registerSelf(master, mk);
      return { status: 'ok', isMaster: !!mk };
    } catch (e) {
      if (!silent) throw e;
      return { status: 'error', error: e };
    } finally {
      pollBusy = false;
    }
  }

  /* ------------------------------------------------------------ Modal & Card UI */

  function closeOverlay(id) {
    const el = document.getElementById(id);
    if (el) el.classList.add('hidden');
  }

  function makeShell(id, title, wide) {
    let ov = document.getElementById(id);
    if (!ov) {
      ov = document.createElement('div');
      ov.className = 'rl-master-ov hidden';
      ov.id = id;
      ov.innerHTML =
        '<div class="rl-master-modal' + (wide ? ' wide' : '') + '" role="dialog" aria-modal="true">' +
          '<div class="rl-master-mhead"><h3 class="rl-master-mtitle"></h3>' +
          '<button type="button" class="rl-master-x" aria-label="Close">&times;</button></div>' +
          '<div class="rl-master-mbody"></div>' +
        '</div>';
      ov.addEventListener('click', (e) => {
        if (e.target === ov || e.target.closest('.rl-master-x')) closeOverlay(id);
      });
      document.body.appendChild(ov);
    }
    ov.querySelector('.rl-master-mtitle').textContent = title;
    ov.classList.remove('hidden');
    return ov.querySelector('.rl-master-mbody');
  }

  function openFormDialog(title, intro, fields, btnLabel, onSubmit, danger) {
    const id = 'rl-ov-master-form';
    const body = makeShell(id, title, false);
    body.innerHTML =
      '<p class="ota-meta" style="margin:0 0 12px;">' + esc(intro) + '</p>' +
      fields.map((f, i) =>
        '<div class="rl-mfield"><label for="rl-mf-' + i + '">' + esc(f.label) + '</label>' +
        (f.type === 'textarea'
          ? '<textarea id="rl-mf-' + i + '" rows="4" spellcheck="false" autocapitalize="off" placeholder="' + esc(f.placeholder || '') + '">' + esc(f.value || '') + '</textarea>'
          : '<input type="' + esc(f.type || 'password') + '" id="rl-mf-' + i + '" autocomplete="' + esc(f.auto || 'off') + '" autocapitalize="off" spellcheck="false" placeholder="' + esc(f.placeholder || '') + '" value="' + esc(f.value || '') + '">') +
        '</div>'
      ).join('') +
      (fields.some((f) => (f.type || 'password') === 'password')
        ? '<label class="rl-mcheck"><input type="checkbox" id="rl-mf-show"> <span>Show password</span></label>'
        : '') +
      '<p class="rl-merr" id="rl-mf-err" hidden></p>' +
      '<div class="controls-row" style="margin-top:14px;">' +
        '<button type="button" class="' + (danger ? 'btn-danger' : 'btn-primary') + '" id="rl-mf-go">' + esc(btnLabel) + '</button>' +
        '<button type="button" class="btn-ghost" id="rl-mf-cancel">Cancel</button>' +
      '</div>';

    const showBox = body.querySelector('#rl-mf-show');
    if (showBox) {
      showBox.onchange = () => {
        body.querySelectorAll('input[id^="rl-mf-"]').forEach((inp, idx) => {
          if ((fields[idx].type || 'password') === 'password') inp.type = showBox.checked ? 'text' : 'password';
        });
      };
    }
    body.querySelector('#rl-mf-cancel').onclick = () => closeOverlay(id);
    const goBtn = body.querySelector('#rl-mf-go');
    const errEl = body.querySelector('#rl-mf-err');
    const run = async () => {
      errEl.hidden = true;
      const vals = fields.map((_, i) => body.querySelector('#rl-mf-' + i).value);
      goBtn.disabled = true;
      const orig = goBtn.textContent;
      goBtn.textContent = 'Working…';
      try {
        await onSubmit(vals);
        closeOverlay(id);
      } catch (e) {
        errEl.textContent = e.message || 'Operation failed';
        errEl.hidden = false;
      } finally {
        goBtn.disabled = false;
        goBtn.textContent = orig;
      }
    };
    goBtn.onclick = run;
    body.querySelectorAll('input').forEach((inp) => {
      inp.addEventListener('keydown', (e) => { if (e.key === 'Enter') { e.preventDefault(); run(); } });
    });
    const first = body.querySelector('input, textarea');
    if (first) first.focus();
  }

  function showLockOverlay() {
    const st = getState().lock;
    if (!st) return;
    const id = 'rl-ov-lock';
    const blocked = st.kind === 'blocked';
    const body = makeShell(id, blocked ? 'This device is blocked' : 'This device was signed out', false);
    const xBtn = document.querySelector('#' + id + ' .rl-master-x');
    if (xBtn) xBtn.style.display = 'none';
    body.innerHTML =
      '<p class="ota-meta" style="margin:0 0 10px;">' +
      (blocked
        ? 'A Master device blocked this login and cleared its saved keys.'
        : 'A Master device signed this login out and cleared its saved keys.') +
      '</p>' +
      '<p class="ota-meta" style="margin:0 0 14px;">' + esc(fmt(st.at)) + (st.by ? ' · by ' + esc(st.by) : '') + '</p>' +
      '<div class="controls-row">' +
        '<button type="button" class="btn-primary" id="rl-lock-retry">Check Access Again</button>' +
        '<button type="button" class="btn-ghost" id="rl-lock-login">Log in as Master</button>' +
      '</div>';
    body.querySelector('#rl-lock-retry').onclick = async () => {
      const r = await checkInboxAndSync(true);
      if (r && r.status === 'ok') { closeOverlay(id); renderCard(); toast('Access restored.'); }
      else toast('Still restricted by Master.');
    };
    body.querySelector('#rl-lock-login').onclick = () => {
      closeOverlay(id);
      openLoginDialog();
    };
  }

  function openCreateDialog() {
    const kCount = countPopulatedKeys(collectKeyBundle());
    openFormDialog(
      'Create Master Account & Key Vault',
      'Protects all ' + kCount + ' keys & settings on this device with one Master Password (PBKDF2-SHA256 + AES-256-GCM) and lets you grant Master Access or push all keys to any new phone/browser in one tap.',
      [
        { label: 'Master password (min ' + PW_MIN + ' chars)', type: 'password', auto: 'new-password' },
        { label: 'Confirm master password', type: 'password', auto: 'new-password' },
      ],
      'Create Master Account',
      async (v) => {
        if (v[0] !== v[1]) throw new Error('Passwords do not match.');
        await createMaster(v[0]);
        toast('Master account created & ' + kCount + ' keys encrypted in vault.');
        renderCard();
      }
    );
  }

  function openLoginDialog() {
    openFormDialog(
      'Log in as Master',
      'Enter your Master Password to unlock Master Access and automatically fill all saved keys, IDs, and coordinates on this device.',
      [{ label: 'Master password', type: 'password', auto: 'current-password' }],
      'Log in & Sync Keys',
      async (v) => {
        const res = await loginMaster(v[0]);
        toast('Logged in as Master! Imported ' + res.imported + ' keys & settings.');
        renderCard();
      }
    );
  }

  function openSaveVaultDialog() {
    const kCount = countPopulatedKeys(collectKeyBundle());
    openFormDialog(
      'Update Cloud Key Vault',
      'Re-encrypts all ' + kCount + ' current keys & coordinates on this device into Firebase /masterVault so future logins always get the latest keys.',
      [{ label: 'Confirm master password', type: 'password', auto: 'current-password' }],
      'Save Keys to Vault',
      async (v) => {
        const n = await saveVaultToCloud(v[0]);
        toast('Updated encrypted vault with ' + n + ' keys & settings.');
        renderCard();
      }
    );
  }

  function openExportSetupKeyDialog() {
    openFormDialog(
      'Copy Master Setup Key (RLMK1)',
      'Generates a single encrypted setup string containing your Firebase host, RTDB secret, GitHub PAT, Gemini key, and coordinates. Paste it on any new device to set up everything at once.',
      [{ label: 'Master password', type: 'password', auto: 'current-password' }],
      'Generate & Copy Key',
      async (v) => {
        const code = await exportSetupKey(v[0]);
        try {
          await navigator.clipboard.writeText(code);
          toast('Master Setup Key copied to clipboard!');
        } catch (_) {
          // Fallback modal with selectable text
          const body = makeShell('rl-ov-setup-out', 'Master Setup Key', false);
          body.innerHTML =
            '<p class="ota-meta" style="margin:0 0 8px;">Copy this single encrypted key and paste it on your new device under <b>Import Master Setup Key</b>:</p>' +
            '<textarea class="rl-mcode" rows="5" readonly>' + esc(code) + '</textarea>' +
            '<div class="controls-row" style="margin-top:10px;"><button type="button" class="btn-primary" id="rl-copy-code">Copy</button></div>';
          body.querySelector('#rl-copy-code').onclick = () => {
            const ta = body.querySelector('textarea');
            ta.select();
            try { document.execCommand('copy'); toast('Copied!'); } catch (_) {}
          };
        }
      }
    );
  }

  function openImportSetupKeyDialog() {
    openFormDialog(
      'Import Master Setup Key',
      'Paste the single RLMK1.… key from your other device and enter your Master Password. All Firebase, GitHub, Gemini keys and location coordinates will be filled automatically.',
      [
        { label: 'Master Setup Key (starts with RLMK1.)', type: 'textarea', placeholder: 'RLMK1.…' },
        { label: 'Master password', type: 'password', auto: 'current-password' },
      ],
      'Import All Keys',
      async (v) => {
        const res = await importSetupKey(v[0], v[1]);
        toast('Imported ' + res.count + ' keys & settings' + (res.masterLoggedIn ? ' and logged in as Master!' : '!'));
        renderCard();
      }
    );
  }

  function openChangePwDialog() {
    openFormDialog(
      'Change Master Password',
      'Re-encrypts both your Master Key and your Key Vault with a new password.',
      [
        { label: 'Current password', type: 'password', auto: 'current-password' },
        { label: 'New password (min ' + PW_MIN + ' chars)', type: 'password', auto: 'new-password' },
        { label: 'Confirm new password', type: 'password', auto: 'new-password' },
      ],
      'Change Password',
      async (v) => {
        if (v[1] !== v[2]) throw new Error('New passwords do not match.');
        await changeMasterPassword(v[0], v[1]);
        toast('Master password updated.');
      }
    );
  }

  function openReplaceKeyDialog() {
    openFormDialog(
      'Replace Master Key',
      'Immediately ends Master sessions on every other device (use if a phone is lost or stolen). This device stays logged in as Master.',
      [
        { label: 'Current master password', type: 'password', auto: 'current-password' },
        { label: 'New password (optional)', type: 'password', auto: 'new-password' },
      ],
      'Replace Master Key',
      async (v) => {
        await replaceMasterKey(v[0], v[1]);
        toast('Master key replaced. All other master logins ended.');
        renderCard();
      },
      true
    );
  }

  function openRenameDialog(me) {
    openFormDialog(
      'Rename This Device',
      'Choose a clear name so you recognize this phone or browser in Manage Devices.',
      [{ label: 'Device name', type: 'text', value: me.name }],
      'Save Name',
      async (v) => {
        const nm = await renameSelf(v[0]);
        toast('Renamed to ' + nm);
        renderCard();
      }
    );
  }

  async function openDevicesManager() {
    const id = 'rl-ov-devices';
    const body = makeShell(id, 'Manage Devices & Grant Access', true);
    body.innerHTML = '<p class="ota-meta">Loading connected devices from Firebase…</p>';
    let master, allDevs, me;
    try {
      me = await getIdentity(true);
      master = await readMaster();
      allDevs = (await fbGet('masterVault/devices')) || {};
    } catch (e) {
      body.innerHTML = '<p class="rl-merr">' + esc(e.message || 'Could not load devices.') + '</p>';
      return;
    }

    const rows = [];
    for (const devId of Object.keys(allDevs)) {
      const rec = allDevs[devId];
      if (!rec || !rec.id) continue;
      const isM = !!(master && rec.masterProof && rec.masterProofAt && await verifyText(master.pub, claimText(rec.id, rec.masterProofAt), rec.masterProof));
      const inbox = await readInbox(rec.id).catch(() => null);
      let status = 'active';
      if (inbox && inbox.cmd && master && await verifyText(master.pub, cmdText(inbox.cmd), inbox.cmd.sig)) {
        if (inbox.cmd.action === 'block') status = 'blocked';
        else if (inbox.cmd.action === 'terminate') status = 'signed-out';
      }
      const pendingGrant = !!(inbox && inbox.grant);
      rows.push({ rec, isMaster: isM, status, pendingGrant, mine: me && rec.id === me.id });
    }
    rows.sort((a, b) => (b.rec.lastSeen || 0) - (a.rec.lastSeen || 0));

    if (!rows.length) {
      body.innerHTML = '<p class="ota-meta">No devices registered yet.</p>';
      return;
    }

    body.innerHTML =
      '<p class="ota-meta" style="margin:0 0 12px;">' + rows.length + ' registered device' + (rows.length === 1 ? '' : 's') + '. Tap <b>Grant Master + All Keys</b> or <b>Send All Keys</b> to push every API key, secret &amp; coordinate to another login automatically.</p>' +
      '<div class="rl-dev-list">' +
      rows.map((r) => {
        const d = r.rec;
        const badges =
          (r.mine ? '<span class="status-pill info">This device</span>' : '') +
          (r.isMaster ? '<span class="status-pill ok">★ Master</span>' : '<span class="status-pill">Standard</span>') +
          (r.status === 'blocked' ? '<span class="status-pill err">Blocked</span>' : '') +
          (r.status === 'signed-out' ? '<span class="status-pill warn">Signed out</span>' : '') +
          (r.pendingGrant ? '<span class="status-pill info">Keys queued</span>' : '');
        const actions = r.mine
          ? '<span class="ota-meta" style="font-size:11px;">Current session</span>'
          : '<button type="button" class="btn-primary rl-dev-btn" data-act="grant-master" data-id="' + esc(d.id) + '">Grant Master + All Keys</button>' +
            '<button type="button" class="btn-ghost rl-dev-btn" data-act="send-keys" data-id="' + esc(d.id) + '">Send All Keys</button>' +
            (r.status === 'blocked'
              ? '<button type="button" class="btn-ghost rl-dev-btn" data-act="allow" data-id="' + esc(d.id) + '">Allow</button>'
              : (!r.isMaster
                ? '<button type="button" class="btn-ghost rl-dev-btn" data-act="signout" data-id="' + esc(d.id) + '">Sign Out</button>' +
                  '<button type="button" class="btn-danger rl-dev-btn" data-act="block" data-id="' + esc(d.id) + '">Block</button>'
                : '')) +
            '<button type="button" class="btn-ghost rl-dev-btn" data-act="forget" data-id="' + esc(d.id) + '">Forget</button>';
        return (
          '<div class="rl-dev-card">' +
            '<div class="rl-dev-top"><b>' + esc(d.name || shortId(d.id)) + '</b> <span class="rl-dev-badges">' + badges + '</span></div>' +
            '<div class="ota-meta" style="font-size:11px;margin:4px 0 8px;">' +
              'ID ' + esc(shortId(d.id)) + ' · ' + esc((d.env && d.env.summary) || '') +
              (d.env && d.env.display ? ' · ' + esc(d.env.display) : '') +
              ' · Keys: <b>' + (d.keysCount || 0) + '</b> · Last seen ' + esc(fmt(d.lastSeen)) +
            '</div>' +
            '<div class="controls-row" style="gap:6px;">' + actions + '</div>' +
          '</div>'
        );
      }).join('') +
      '</div>';

    body.onclick = async (e) => {
      const btn = e.target.closest('[data-act]');
      if (!btn) return;
      const act = btn.dataset.act;
      const targetId = btn.dataset.id;
      const row = rows.find((x) => x.rec.id === targetId);
      if (!row) return;
      const nm = row.rec.name || shortId(targetId);

      if (act === 'grant-master') {
        openFormDialog(
          'Grant Master Access to ' + nm,
          'Encrypts all ' + countPopulatedKeys(collectKeyBundle()) + ' keys, coordinates, AND Master Access specifically for ' + nm + '. It will apply automatically on that device.',
          [{ label: 'Confirm master password', type: 'password', auto: 'current-password' }],
          'Grant Master + Send All Keys',
          async (v) => {
            const n = await grantDeviceAccess(row.rec, true, v[0]);
            toast('Sent Master Access + ' + n + ' keys to ' + nm + '!');
            openDevicesManager();
          }
        );
      } else if (act === 'send-keys') {
        btn.disabled = true;
        try {
          const n = await grantDeviceAccess(row.rec, false, null);
          toast('Sent ' + n + ' encrypted keys to ' + nm + '!');
          openDevicesManager();
        } catch (err) {
          toast(err.message || 'Failed to send keys');
          btn.disabled = false;
        }
      } else if (act === 'signout') {
        btn.disabled = true;
        try {
          await sendCommand(targetId, 'terminate', true);
          toast('Sign-out & key wipe sent to ' + nm + '.');
          openDevicesManager();
        } catch (err) { toast(err.message); btn.disabled = false; }
      } else if (act === 'block') {
        btn.disabled = true;
        try {
          await sendCommand(targetId, 'block', true);
          toast('Blocked ' + nm + ' and queued key wipe.');
          openDevicesManager();
        } catch (err) { toast(err.message); btn.disabled = false; }
      } else if (act === 'allow') {
        btn.disabled = true;
        try {
          await sendCommand(targetId, 'allow', false);
          toast('Allowed ' + nm + ' again.');
          openDevicesManager();
        } catch (err) { toast(err.message); btn.disabled = false; }
      } else if (act === 'forget') {
        btn.disabled = true;
        try {
          await forgetDevice(targetId);
          toast('Removed ' + nm + '.');
          openDevicesManager();
        } catch (err) { toast(err.message); btn.disabled = false; }
      }
    };
  }

  /* --------------------------------------------------- Main settings card UI */

  async function renderCard() {
    const slot = document.getElementById('master-key-slot');
    const pill = document.getElementById('master-status-pill');
    const summaryEl = document.getElementById('master-key-summary');
    if (!slot) return;

    const me = await getIdentity(true).catch(() => null);
    if (!me) {
      slot.innerHTML = '<p class="ota-meta">Web Crypto / IndexedDB unavailable in this browser context.</p>';
      return;
    }

    const localBundle = collectKeyBundle();
    const localCount = countPopulatedKeys(localBundle);

    let master = null;
    let isMaster = false;
    let authBlocked = false;
    let netErr = null;
    try {
      master = await readMaster();
      if (master) isMaster = !!(await myMasterKey(master));
    } catch (e) {
      if (e && e.authError) authBlocked = true;
      else netErr = e;
    }

    if (pill) {
      if (isMaster) { pill.textContent = '★ Master'; pill.className = 'status-pill ok'; }
      else if (master) { pill.textContent = 'Device'; pill.className = 'status-pill info'; }
      else if (authBlocked) { pill.textContent = 'Key Needed'; pill.className = 'status-pill warn'; }
      else { pill.textContent = 'Not Set Up'; pill.className = 'status-pill'; }
    }

    if (summaryEl) {
      summaryEl.innerHTML = isMaster
        ? 'Logged in as <b>Master</b> on <b>' + esc(me.name) + '</b> · ' + localCount + ' keys synced.'
        : (master
          ? 'Master account active (' + (master.vaultKeysCount || 0) + ' keys in vault). Log in as Master or approve this device from an existing Master login.'
          : 'Eliminate entering 5 separate keys on new logins: lock all keys under 1 Master Password or grant access to new devices in one tap.');
    }

    let btns = '';
    let hint = '';
    if (authBlocked) {
      btns =
        '<button type="button" class="btn-primary" data-m="import">Import Master Setup Key</button>' +
        '<button type="button" class="btn-ghost" data-m="retry">Retry</button>';
      hint = 'Firebase RTDB requires your DB secret before reading /masterVault. Paste your single RLMK1.… Master Setup Key from another device to fill all keys automatically.';
    } else if (netErr) {
      btns =
        '<button type="button" class="btn-primary" data-m="import">Import Master Setup Key</button>' +
        '<button type="button" class="btn-ghost" data-m="retry">Retry</button>';
      hint = 'Could not reach Firebase right now (' + esc(netErr.message || 'offline') + ').';
    } else if (!master) {
      btns =
        '<button type="button" class="btn-primary" data-m="create">Create Master Account</button>' +
        '<button type="button" class="btn-ghost" data-m="import">Import Master Setup Key</button>';
      hint = 'Creates an encrypted Master Key Vault in Firebase storing your ' + localCount + ' current keys, IDs, and coordinates so future logins need only 1 password or 1-tap approval.';
    } else if (isMaster) {
      btns =
        '<button type="button" class="btn-primary" data-m="manage">Manage Devices &amp; Grant Access</button>' +
        '<button type="button" class="btn-ghost" data-m="save-vault">Save Keys to Vault</button>' +
        '<button type="button" class="btn-ghost" data-m="export">Copy Master Setup Key</button>' +
        '<button type="button" class="btn-ghost" data-m="change-pw">Change Password</button>' +
        '<button type="button" class="btn-ghost" data-m="replace-key">Replace Master Key</button>' +
        '<button type="button" class="btn-ghost" data-m="logout">Log Out of Master</button>';
      hint = 'You are Master on this device. Open <b>Manage Devices</b> to grant Master Access &amp; push all ' + localCount + ' keys to any new phone, browser, or APK login in one tap.';
    } else {
      btns =
        '<button type="button" class="btn-primary" data-m="login">Log in as Master (Pull All Keys)</button>' +
        '<button type="button" class="btn-ghost" data-m="check-grant">Check for Approved Access</button>' +
        '<button type="button" class="btn-ghost" data-m="import">Import Master Setup Key</button>';
      hint = 'Either enter your 1 Master Password to pull all keys immediately, OR approve <b>' + esc(me.name) + '</b> (ID ' + esc(shortId(me.id)) + ') from your existing Master device.';
    }

    const keysPreview = KEY_SPEC.filter((k) => !!localBundle.keys[k.id]).map((k) => k.label);

    slot.innerHTML =
      '<div class="rl-dev-self">' +
        '<div><b>' + esc(me.name) + '</b> <span class="ota-meta" style="font-size:11px;">· ID ' + esc(shortId(me.id)) + '</span></div>' +
        '<div class="ota-meta" style="font-size:11px;margin-top:3px;">Active keys on this device (' + localCount + '): ' + (keysPreview.length ? esc(keysPreview.join(', ')) : 'None yet') + '</div>' +
      '</div>' +
      '<div class="controls-row" style="margin:10px 0 8px;gap:6px;">' + btns + '<button type="button" class="btn-ghost" data-m="rename">Rename Device</button></div>' +
      '<div class="ota-meta" style="font-size:11.5px;">' + hint + '</div>';

    slot.onclick = async (e) => {
      const b = e.target.closest('[data-m]');
      if (!b) return;
      const act = b.dataset.m;
      if (act === 'create') openCreateDialog();
      else if (act === 'login') openLoginDialog();
      else if (act === 'manage') openDevicesManager();
      else if (act === 'save-vault') openSaveVaultDialog();
      else if (act === 'export') openExportSetupKeyDialog();
      else if (act === 'import') openImportSetupKeyDialog();
      else if (act === 'change-pw') openChangePwDialog();
      else if (act === 'replace-key') openReplaceKeyDialog();
      else if (act === 'rename') openRenameDialog(me);
      else if (act === 'retry') renderCard();
      else if (act === 'logout') {
        await logoutMaster();
        toast('Logged out of Master.');
        renderCard();
      } else if (act === 'check-grant') {
        b.disabled = true;
        try {
          const r = await checkInboxAndSync(false);
          if (r && r.status === 'granted') {
            renderCard();
          } else {
            toast('No pending key grant yet. Approve "' + me.name + '" on your Master device.');
          }
        } catch (err) {
          toast(err.message || 'Check failed');
        } finally {
          b.disabled = false;
        }
      }
    };
  }

  /* --------------------------------------------------------------- Bootstrap */

  function initMaster() {
    if (getState().lock) showLockOverlay();
    renderCard();
    // Register this device & poll for any granted keys or signed commands
    setTimeout(() => {
      checkInboxAndSync(true).then(() => renderCard()).catch(() => {});
    }, 1200);
    if (!pollTimer) {
      pollTimer = setInterval(() => {
        if (!document.hidden) checkInboxAndSync(true).catch(() => {});
      }, POLL_MS);
    }
  }

  if (document.readyState === 'loading') {
    document.addEventListener('DOMContentLoaded', initMaster);
  } else {
    initMaster();
  }

  root.RLMaster = {
    renderCard,
    checkInboxAndSync,
    openDevicesManager,
    openLoginDialog,
    openImportSetupKeyDialog,
    collectKeyBundle,
    applyKeyBundle,
    isMaster: () => !!getState().masterSession,
  };
})(typeof window !== 'undefined' ? window : globalThis);
