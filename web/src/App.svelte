<script>
  import { onMount, onDestroy, tick } from 'svelte';

  let canvas, videoStage, ws;
  let statusTimer, healthTimer, deviceLogTimer, reconnectTimer, toastTimer;
  let activeModal = '', settingsTab = 'camera', showDetails = false, showMore = false, debugLogging = false;
  let connected = false, streamState = 'Connecting', connectionText = 'Connecting';
  let detailedLogging = false, saving = false, scanning = false, connectingWifi = false, rebootConfirm = false, factoryConfirm = false;
  let toast = '', wifiNetworks = [], wifiSsid = '', wifiPass = '', wifiMessage = '';
  let clipboardFallbackText = '', clipboardArea;
  let config = {
    fps: 60, quality: 12, resolution: 3, bootMode: 'AP', streamMode: 'latest', pendingCap: 8,
    metricLogging: true, metricBatch: 10, flowControl: 'render_ack', xclkHz: 24000000,
    brightness: 0, contrast: 0, saturation: 0, gainCeiling: 4, aeLevel: 0, aec2: false,
    flash: false, flashLevel: 100, hmirror: false, vflip: false, awb: true, agc: true, aec: true
  };
  // Preset table and gain labels are owned by the firmware, so the browser only
  // sends a preset id and shows whatever the device reports back.
  let presets = [];
  let activePreset = '';
  let gainLabels = ['2X', '4X', '8X', '16X', '32X', '64X', '128X'];
  let presetBusy = false, flashBusy = false;
  // Discrete camera-clock presets offered by the firmware (no free slider).
  let xclkOptions = [8000000, 10000000, 15000000, 20000000, 24000000];
  let server = {}, logs = [], deviceLogs = [], lastDeviceLogId = 0;
  let deviceLogInFlight = false, lastDeviceFetchAt = 0, lastDeviceBootId = 0;
  let seenDeviceLogKeys = new Set();
  let lastFrameAt = 0, lastRenderAt = 0, renderFps = 0, decodeMs = 0, receivedBytes = 0, receivedFrames = 0, decodeBusy = false, clientFrameQueue = [], lastRenderedSeq = 0, ackFrames = 0, clientDroppedFrames = 0, receiveToRenderMs = 0, captureToRenderMs = NaN, captureToReceiveMs = NaN, deviceClockOffsetMs = null, clockSyncRttMs = NaN;
  let sessionStarted = Date.now(), clientMemory = null, fullscreen = false, apiInFlight = false;
  let clientStats = {
    frameInterval: { current: 0, min: Infinity, max: 0, samples: [] },
    decode: { current: 0, min: Infinity, max: 0, samples: [] },
    render: { current: 0, min: Infinity, max: 0, samples: [] },
    pipeline: { current: 0, min: Infinity, max: 0, samples: [] },
    captureTransit: { current: 0, min: Infinity, max: 0, samples: [] },
    captureAge: { current: 0, min: Infinity, max: 0, samples: [] },
    bytes: { current: 0, min: Infinity, max: 0, samples: [] }
  };

  const DB_NAME = 'echocam-diagnostics-v1';
  const DB_VERSION = 1;
  const SEGMENT_LIMIT = 128 * 1024;
  let dbPromise;
  let lastStallState = '';
  let socketOpenedAt = 0;

  function openDb() {
    if (dbPromise) return dbPromise;
    dbPromise = new Promise((resolve, reject) => {
      if (!('indexedDB' in window)) return reject(new Error('IndexedDB is unavailable'));
      const req = indexedDB.open(DB_NAME, DB_VERSION);
      req.onupgradeneeded = () => {
        const db = req.result;
        if (!db.objectStoreNames.contains('events')) {
          const store = db.createObjectStore('events', { keyPath: 'id', autoIncrement: true });
          store.createIndex('createdAt', 'createdAt');
        }
      };
      req.onsuccess = () => resolve(req.result);
      req.onerror = () => reject(req.error || new Error('IndexedDB open failed'));
    });
    return dbPromise;
  }

  async function dbAddEvents(events) {
    if (!events?.length) return;
    try {
      const db = await openDb();
      await new Promise((resolve, reject) => {
        const tx = db.transaction('events', 'readwrite');
        const store = tx.objectStore('events');
        for (const event of events) store.add(event);
        tx.oncomplete = resolve; tx.onerror = () => reject(tx.error);
      });
      await trimLocalHistory(db);
    } catch (error) {
      console.warn('Diagnostic persistence failed', error);
    }
  }
  function dbAddEvent(event) { dbAddEvents([event]); }

  async function trimLocalHistory(db) {
    const tx = db.transaction('events', 'readwrite');
    const store = tx.objectStore('events');
    const countReq = store.count();
    countReq.onsuccess = () => {
      const excess = Math.max(0, countReq.result - 60000);
      if (!excess) return;
      let removed = 0;
      const cursorReq = store.openCursor();
      cursorReq.onsuccess = () => {
        const cursor = cursorReq.result;
        if (cursor && removed < excess) { cursor.delete(); removed++; cursor.continue(); }
      };
    };
  }

  async function readAllEvents() {
    const db = await openDb();
    return new Promise((resolve, reject) => {
      const req = db.transaction('events', 'readonly').objectStore('events').getAll();
      req.onsuccess = () => resolve(req.result || []);
      req.onerror = () => reject(req.error);
    });
  }

  async function clearLocalHistory() {
    const db = await openDb();
    await new Promise((resolve, reject) => {
      const tx = db.transaction('events', 'readwrite');
      tx.objectStore('events').clear(); tx.oncomplete = resolve; tx.onerror = () => reject(tx.error);
    });
  }

  function pushLog(level, message, detail = '', persist = true) {
    // When debugging is off the browser keeps only meaningful events: no TRACE
    // chatter, and no IndexedDB writes for routine INFO lines.
    if (!debugLogging && level === 'TRACE') return;
    const event = { timestamp: new Date().toISOString(), elapsedMs: Math.round(performance.now()), level, source: 'browser', message, detail: String(detail || '') };
    logs = [...logs, event].slice(-500);
    if (persist && (debugLogging || level === 'ERROR' || level === 'WARN')) dbAddEvent(event);
    if (showDetails) console.debug(`[${level}] ${message}`, detail);
  }

  function notify(message) { toast = message; clearTimeout(toastTimer); toastTimer = setTimeout(() => toast = '', 2600); }
  function fmt(value, digits = 1) { return Number.isFinite(Number(value)) ? Number(value).toFixed(digits) : '—'; }
  function formatBytes(n) { if (!Number.isFinite(Number(n))) return '—'; n = Number(n); return n < 1024 ? `${n} B` : n < 1048576 ? `${(n / 1024).toFixed(1)} KB` : `${(n / 1048576).toFixed(2)} MB`; }
  function sample(metric, value) {
    if (!Number.isFinite(value) || value < 0) return;
    const m = clientStats[metric]; m.current = value; m.min = Math.min(m.min, value); m.max = Math.max(m.max, value);
    m.samples.push(Number(value.toFixed(2))); if (m.samples.length > 120) m.samples.shift();
    clientStats = { ...clientStats, [metric]: { ...m } };
  }
  function p95(metric) {
    const values = [...(clientStats[metric]?.samples || [])].sort((a, b) => a - b);
    return values.length ? values[Math.min(values.length - 1, Math.ceil(values.length * 0.95) - 1)] : NaN;
  }

  async function api(path, options = {}) {
    const started = performance.now();
    const response = await fetch(path, { cache: 'no-store', ...options, headers: { ...(options.body ? { 'Content-Type': 'application/json' } : {}), ...(options.headers || {}) } });
    const duration = performance.now() - started;
    const body = await response.json().catch(() => ({}));
    pushLog(response.ok ? 'TRACE' : 'ERROR', 'HTTP request', `${options.method || 'GET'} ${path} status=${response.status} duration_ms=${duration.toFixed(1)}`, false);
    if (!response.ok) throw new Error(body.error || `HTTP ${response.status}`);
    return body;
  }

  async function loadConfig() {
    try {
      const data = await api('/api/config');
      config = {
        ...config, ...data,
        fps: Number(data.fps ?? config.fps),
        quality: Number(data.quality ?? config.quality),
        resolution: Number(data.resolution ?? config.resolution),
        pendingCap: Number(data.pendingCap ?? config.pendingCap),
        streamMode: data.streamMode || config.streamMode,
        metricLogging: data.metricLogging === true,
        metricBatch: Number(data.metricBatch ?? 10),
        xclkHz: Number(data.xclkHz ?? config.xclkHz),
        brightness: Number(data.brightness ?? 0),
        contrast: Number(data.contrast ?? 0),
        saturation: Number(data.saturation ?? 0),
        gainCeiling: Number(data.gainCeiling ?? 4),
        aeLevel: Number(data.aeLevel ?? 0),
        aec2: !!data.aec2,
        flash: !!data.flash,
        flashLevel: Number(data.flashLevel ?? 100),
        hmirror: !!data.hmirror,
        vflip: !!data.vflip,
        awb: data.awb !== false,
        agc: data.agc !== false,
        aec: data.aec !== false
      };
      if (Array.isArray(data.xclkOptions) && data.xclkOptions.length) xclkOptions = data.xclkOptions.map(Number);
      if (Array.isArray(data.gainCeilingOptions) && data.gainCeilingOptions.length) gainLabels = data.gainCeilingOptions.map(String);
      presets = Array.isArray(data.presets) ? data.presets : presets;
      activePreset = data.activePreset || '';
      detailedLogging = !!data.detailedLogging;
      debugLogging = data.metricLogging === true;
      pushLog('INFO', 'Device configuration synchronized', JSON.stringify(data), false);
    } catch (error) { pushLog('ERROR', 'Config API unavailable', error.message); }
  }

  async function loadStatus() {
    if (apiInFlight) return;
    apiInFlight = true;
    try { server = await api('/api/status'); }
    catch (error) { pushLog('WARN', 'Device status request failed', error.message); }
    finally { apiInFlight = false; }
  }

  async function loadDeviceLogs() {
    if (deviceLogInFlight) return;
    deviceLogInFlight = true;
    try {
      let data = await api(`/api/logs?after=${lastDeviceLogId}`);
      if (lastDeviceBootId && data.bootId && data.bootId !== lastDeviceBootId) {
        lastDeviceLogId = 0;
        data = await api('/api/logs?after=0');
      }
      lastDeviceBootId = data.bootId || lastDeviceBootId;
      lastDeviceFetchAt = Date.now();
      if (data.gapDetected) pushLog('ERROR', 'ESP32 diagnostic ring buffer overflow', `estimated_missing_events=${data.lostEstimate || 'unknown'}`);
      const newRows = [];
      if (Array.isArray(data.logs)) {
        for (const item of data.logs) {
          const key = `${item.bootId || data.bootId}:${item.id}`;
          if (!seenDeviceLogKeys.has(key)) {
            seenDeviceLogKeys.add(key);
            const { id: deviceId, ...deviceFields } = item;
            const row = { ...deviceFields, deviceId, source: 'device', deviceKey: key, timestamp: new Date(Date.now() - Math.max(0, (server.uptimeSec || 0) * 1000 - item.ms)).toISOString() };
            deviceLogs = [...deviceLogs, row].slice(-500);
            newRows.push(row);
          }
          lastDeviceLogId = Math.max(lastDeviceLogId, item.id);
        }
      }
      if (newRows.length) dbAddEvents(newRows);
    } catch (error) { pushLog('WARN', 'Device log retrieval failed', error.message); }
    finally { deviceLogInFlight = false; }
  }

  function connectWebSocket() {
    if (!navigator.onLine) { streamState = 'Offline'; connectionText = 'Offline'; return; }
    if (ws && ws.readyState !== WebSocket.CLOSED) return;
    const protocol = location.protocol === 'https:' ? 'wss:' : 'ws:';
    const url = `${protocol}//${location.hostname}:81/ws`;
    streamState = 'Connecting'; connectionText = 'Connecting';
    pushLog('INFO', 'WebSocket connect requested', url);
    const current = new WebSocket(url); ws = current; current.binaryType = 'arraybuffer';
    current.onopen = () => {
      if (ws !== current) return;
      connected = true; socketOpenedAt = performance.now();
      lastFrameAt = 0; lastRenderAt = 0; lastStallState = ''; clientFrameQueue = []; clientDroppedFrames = 0;
      deviceClockOffsetMs = null; clockSyncRttMs = NaN; captureToReceiveMs = NaN; captureToRenderMs = NaN;
      const clientT0 = performance.now();
      try { current.send(JSON.stringify({ type: 'sync', clientT0 })); }
      catch (error) { pushLog('WARN', 'Clock sync request failed', error.message); }
      streamState = 'Connected'; connectionText = 'Connected';
      pushLog('INFO', 'WebSocket connected', 'Receive ACK and device/browser clock sync enabled');
    };
    current.onmessage = (event) => {
      if (ws !== current) return;
      if (typeof event.data === 'string') {
        try {
          const message = JSON.parse(event.data);
          if (message.type === 'sync') {
            const clientT1 = performance.now();
            clockSyncRttMs = clientT1 - Number(message.clientT0);
            deviceClockOffsetMs = Number(message.deviceMs) - ((Number(message.clientT0) + clientT1) / 2);
            pushLog('INFO', 'Device/browser clock synchronized', `rtt_ms=${clockSyncRttMs.toFixed(2)} offset_ms=${deviceClockOffsetMs.toFixed(2)}`);
            return;
          }
        } catch (error) { pushLog('WARN', 'Invalid WebSocket control message', error.message); }
        pushLog('WARN', 'Unexpected text frame on video WebSocket', event.data.slice(0, 160)); return;
      }
      if (!(event.data instanceof ArrayBuffer) || event.data.byteLength < 12) {
        pushLog('ERROR', 'Invalid framed JPEG packet', `type=${typeof event.data} bytes=${event.data?.byteLength || 0}`); return;
      }
      const view = new DataView(event.data);
      const magic = view.getUint32(0, true), seq = view.getUint32(4, true), captureMs = view.getUint32(8, true);
      if (magic !== 0x4543484F) { pushLog('ERROR', 'Invalid JPEG frame header', `magic=0x${magic.toString(16)}`); return; }
      const blob = new Blob([event.data.slice(12)], { type: 'image/jpeg' });
      const now = performance.now();
      if (lastFrameAt) sample('frameInterval', now - lastFrameAt);
      lastFrameAt = now; receivedFrames++; receivedBytes += blob.size; sample('bytes', blob.size);
      if (deviceClockOffsetMs !== null) {
        const transit = now - (captureMs - deviceClockOffsetMs);
        captureToReceiveMs = transit >= 0 ? transit : NaN;
        if (Number.isFinite(captureToReceiveMs)) sample('captureTransit', captureToReceiveMs);
      }
      clientFrameQueue = [...clientFrameQueue, { seq, captureMs, blob, receivedAt: now, socket: current }];
      while (clientFrameQueue.length > 8) {
        clientFrameQueue.shift();
        clientDroppedFrames++;
      }
      if (current.readyState === WebSocket.OPEN) {
        try { current.send(JSON.stringify({ type: 'ack', seq, rendered: false })); ackFrames++; }
        catch (error) { pushLog('WARN', 'Receive ACK send failed', error.message); }
      }
      if (!decodeBusy) decodeNext();
    };
    current.onerror = () => {
      if (ws === current) { streamState = 'Transport error'; connectionText = 'Transport error'; pushLog('ERROR', 'WebSocket transport error'); }
    };
    current.onclose = (event) => {
      if (ws !== current) return;
      connected = false; ws = null; clientFrameQueue = [];
      streamState = 'Reconnecting'; connectionText = `Reconnecting (${event.code})`;
      pushLog('WARN', 'WebSocket closed', `code=${event.code} reason=${event.reason || 'none'} clean=${event.wasClean}`);
      clearTimeout(reconnectTimer); reconnectTimer = setTimeout(connectWebSocket, 1500);
    };
  }

  function requestReconnect() {
    clearTimeout(reconnectTimer);
    if (ws && ws.readyState !== WebSocket.CLOSED) {
      pushLog('INFO', 'Manual WebSocket reconnect requested');
      if (ws.readyState !== WebSocket.CLOSING) ws.close(4001, 'manual reconnect');
      return;
    }
    ws = null; connectWebSocket();
  }

  async function decodeNext() {
    if (decodeBusy || !clientFrameQueue.length) return;
    decodeBusy = true;
    const frame = clientFrameQueue[0];
    clientFrameQueue = clientFrameQueue.slice(1);
    let bitmap = null;
    try {
      const start = performance.now(); bitmap = await createImageBitmap(frame.blob); const elapsed = performance.now() - start;
      decodeMs = elapsed; sample('decode', elapsed);
      if (canvas) {
        if (canvas.width !== bitmap.width || canvas.height !== bitmap.height) { canvas.width = bitmap.width; canvas.height = bitmap.height; }
        const ctx = canvas.getContext('2d', { alpha: false, desynchronized: true });
        if (!ctx) throw new Error('Canvas 2D context unavailable');
        const renderStart = performance.now(); ctx.drawImage(bitmap, 0, 0, canvas.width, canvas.height); const renderTime = performance.now() - renderStart;
        sample('render', renderTime);
        if (lastRenderAt) renderFps = 1000 / (performance.now() - lastRenderAt);
        lastRenderAt = performance.now();
        receiveToRenderMs = performance.now() - frame.receivedAt; sample('pipeline', receiveToRenderMs);
        if (deviceClockOffsetMs !== null) {
          const age = performance.now() - (frame.captureMs - deviceClockOffsetMs);
          captureToRenderMs = age >= 0 ? age : NaN;
          if (Number.isFinite(captureToRenderMs)) sample('captureAge', captureToRenderMs);
        }
        lastRenderedSeq = frame.seq;
      }
    } catch (error) { pushLog('ERROR', 'JPEG decode/render failed', `seq=${frame.seq} ${error.message}`); }
    finally {
      if (bitmap) bitmap.close();
      decodeBusy = false;
      if (clientFrameQueue.length) decodeNext();
    }
  }

  function checkStreamHealth() {
    if (saving) return;
    const age = lastRenderAt ? performance.now() - lastRenderAt : (socketOpenedAt ? performance.now() - socketOpenedAt : Infinity);
    let next;
    if (!connected) next = 'Reconnecting';
    else if (age > 5000) next = 'Stalled';
    else if (!lastFrameAt) next = 'Connected';
    else if (age > 1800) next = 'Delayed';
    else next = 'Streaming';
    streamState = next; connectionText = next;
    if (next !== lastStallState && (next === 'Stalled' || next === 'Delayed' || next === 'Streaming')) {
      pushLog(next === 'Streaming' ? 'INFO' : next === 'Delayed' ? 'WARN' : 'ERROR', `Video state: ${next}`, `last_render_age_ms=${Number.isFinite(age) ? Math.round(age) : 'never'} received=${receivedFrames} browser_queue=${clientFrameQueue.length} ack=${ackFrames}`);
      if (next === 'Stalled') {
        captureErrorSnapshot('render_stalled');
        if (ws && ws.readyState === WebSocket.OPEN) {
          pushLog('WARN', 'Closing stalled WebSocket to recover render/ACK pipeline');
          ws.close(4000, 'render stalled');
        }
      }
      lastStallState = next;
    }
  }

  async function captureErrorSnapshot(reason) {
    const snapshot = {
      reason, at: new Date().toISOString(), streamState, connected,
      lastReceiveAgeMs: lastFrameAt ? Math.round(performance.now() - lastFrameAt) : null,
      lastRenderAgeMs: lastRenderAt ? Math.round(performance.now() - lastRenderAt) : null,
      server,
      client: { receivedFrames, receivedBytes, renderFps, decodeMs, receiveToRenderMs, captureToRenderMs, captureToReceiveMs, clockSyncRttMs, deviceClockOffsetMs, clientFrameQueueDepth: clientFrameQueue.length, lastRenderedSeq, ackFrames, clientDroppedFrames, clientStats },
      config
    };
    pushLog('ERROR', 'Diagnostic snapshot captured', JSON.stringify(snapshot));
  }

  async function saveSettings() {
    saving = true;
    try {
      const payload = {
        fps: Number(config.fps), quality: Number(config.quality), resolution: Number(config.resolution),
        pendingCap: Number(config.pendingCap), streamMode: config.streamMode, bootMode: config.bootMode,
        xclkHz: Number(config.xclkHz),
        brightness: Number(config.brightness), contrast: Number(config.contrast), saturation: Number(config.saturation),
        gainCeiling: Number(config.gainCeiling), aeLevel: Number(config.aeLevel), aec2: !!config.aec2,
        flash: !!config.flash, flashLevel: Number(config.flashLevel),
        hmirror: !!config.hmirror, vflip: !!config.vflip,
        awb: !!config.awb, agc: !!config.agc, aec: !!config.aec
      };
      const result = await api('/api/config', { method: 'POST', body: JSON.stringify(payload) });
      if (!result.ok) throw new Error('One or more sensor controls were rejected');
      await loadConfig(); await loadStatus(); activeModal = '';
      notify(result.restartRequired ? 'Settings saved; restart required for some changes' : 'Camera and streaming settings saved');
      pushLog('INFO', 'Camera configuration saved', JSON.stringify(payload));
    } catch (error) { notify(`Save failed: ${error.message}`); pushLog('ERROR', 'Settings save failed', error.message); }
    finally { saving = false; }
  }

  // Presets are applied on the ESP32, not just copied into the form, so one tap
  // changes the live picture and the values survive a page reload.
  async function applyPreset(id) {
    presetBusy = true;
    try {
      const result = await api('/api/preset', { method: 'POST', body: JSON.stringify({ id }) });
      await loadConfig(); await loadStatus();
      notify(`Preset applied: ${result.preset || id}`);
      pushLog('INFO', 'Preset applied on device', JSON.stringify(result));
    } catch (error) { notify(`Preset failed: ${error.message}`); pushLog('ERROR', 'Preset apply failed', error.message); }
    finally { presetBusy = false; }
  }

  // The flash is applied straight away, without the settings modal or a save.
  async function pushFlash(flash, level) {
    flashBusy = true;
    try {
      const result = await api('/api/flash', { method: 'POST', body: JSON.stringify({ flash, level: Number(level) }) });
      config.flash = !!result.flash;
      config.flashLevel = Number(result.level ?? level);
      pushLog('INFO', `Flash ${config.flash ? 'ON' : 'OFF'} at ${config.flashLevel}%`);
    } catch (error) { notify(`Flash failed: ${error.message}`); pushLog('ERROR', 'Flash command failed', error.message); }
    finally { flashBusy = false; }
  }
  function toggleFlash() { return pushFlash(!config.flash, config.flashLevel); }
  function setFlashLevel(level) { config.flashLevel = Number(level); return pushFlash(config.flash, config.flashLevel); }

  async function restoreCameraDefaults() {
    saving = true;
    try { await api('/api/camera/defaults', { method: 'POST' }); await loadConfig(); await loadStatus(); notify('Camera defaults restored'); pushLog('INFO', 'Camera defaults restored'); }
    catch (error) { notify(`Restore failed: ${error.message}`); pushLog('ERROR', 'Camera defaults restore failed', error.message); }
    finally { saving = false; }
  }

  async function scanWifi() { scanning = true; wifiMessage = 'Scanning nearby networks…'; try { const data = await api('/api/wifi/scan'); wifiNetworks = Array.isArray(data.networks) ? data.networks : []; wifiMessage = `${wifiNetworks.length} networks found`; pushLog('INFO', 'Wi-Fi scan completed', `${wifiNetworks.length} networks`); } catch (error) { wifiMessage = `Scan failed: ${error.message}`; pushLog('ERROR', 'Wi-Fi scan failed', error.message); } finally { scanning = false; } }
  async function connectWifi() { if (!wifiSsid.trim()) return; connectingWifi = true; wifiMessage = 'Credentials sent; device is connecting…'; try { await api('/api/wifi/connect', { method: 'POST', body: JSON.stringify({ ssid: wifiSsid.trim(), pass: wifiPass }) }); pushLog('INFO', 'Wi-Fi connection requested', `SSID=${wifiSsid}`); notify('Connection attempt started'); } catch (error) { wifiMessage = `Connection failed: ${error.message}`; pushLog('ERROR', 'Wi-Fi connection request failed', error.message); } finally { connectingWifi = false; } }

  async function setDetailedLogging(enabled) {
    detailedLogging = enabled;
    try { const result = await api('/api/logging', { method: 'POST', body: JSON.stringify({ enabled }) }); detailedLogging = !!result.enabled; pushLog('INFO', `Device detailed diagnostics ${enabled ? 'ENABLED' : 'DISABLED'}`); notify(`Detailed diagnostics ${enabled ? 'ON' : 'OFF'}`); }
    catch (error) { detailedLogging = !enabled; pushLog('ERROR', 'Could not change device logging', error.message); notify('Logging setting failed'); }
  }

  function scheduleTimers() {
    clearInterval(statusTimer);
    clearInterval(deviceLogTimer);
    // Status poll feeds the always-visible FPS cards; it runs slowly when idle
    // and faster only while debugging.
    statusTimer = setInterval(loadStatus, debugLogging ? 2000 : 5000);
    deviceLogTimer = debugLogging ? setInterval(loadDeviceLogs, 2000) : null;
  }

  // One switch for the whole debug channel: device serial metric logging, device
  // detailed logging, and browser log polling. When it is off nothing runs in
  // the background beyond the slow status poll that feeds the visible cards.
  async function setDebugLogging(enabled) {
    debugLogging = enabled;
    scheduleTimers();
    try {
      const batch = Number(config.metricBatch) || 10;
      const metrics = await api('/api/metrics', { method: 'POST', body: JSON.stringify({ enabled, batch }) });
      config.metricLogging = !!metrics.enabled;
      config.metricBatch = Number(metrics.batch ?? batch);
      const detail = await api('/api/logging', { method: 'POST', body: JSON.stringify({ enabled }) });
      detailedLogging = !!detail.enabled;
      notify(`Debug logging ${enabled ? 'ON' : 'OFF'}`);
      pushLog('INFO', `Debug logging ${enabled ? 'ENABLED' : 'DISABLED'}`, 'device metrics + detailed diagnostics + log polling');
      if (enabled) loadDeviceLogs();
    } catch (error) { notify(`Debug toggle failed: ${error.message}`); pushLog('ERROR', 'Debug logging toggle failed', error.message); }
  }
  function toggleDebugLogging() { return setDebugLogging(!debugLogging); }

  async function setMetricLogging(enabled) {
    try {
      const result = await api('/api/metrics', { method: 'POST', body: JSON.stringify({ enabled }) });
      config.metricLogging = !!result.enabled;
      debugLogging = !!result.enabled;
      notify(`Terminal metrics ${enabled ? 'ON' : 'OFF'}`);
      pushLog('INFO', `Terminal metric logging ${enabled ? 'enabled' : 'disabled'}`);
    } catch (error) {
      config.metricLogging = !enabled;
      notify(`Metric toggle failed: ${error.message}`);
      pushLog('ERROR', 'Terminal metric logging toggle failed', error.message);
    }
  }
  async function setMetricBatch(batch) {
    try {
      const result = await api('/api/metrics', { method: 'POST', body: JSON.stringify({ batch }) });
      config.metricBatch = result.batch;
      notify(`Metric batch set to ${batch}`);
      pushLog('INFO', `Terminal metric batch size ${batch}`);
    } catch (error) {
      notify(`Metric batch update failed: ${error.message}`);
      pushLog('ERROR', 'Metric batch update failed', error.message);
    }
  }

  async function rebootDevice() { try { await api('/api/reboot', { method: 'POST' }); rebootConfirm = false; notify('Device rebooting'); pushLog('WARN', 'Device reboot requested'); } catch (error) { notify(`Reboot failed: ${error.message}`); } }
  async function factoryReset() { try { await api('/api/factory-reset', { method: 'POST' }); factoryConfirm = false; notify('Factory reset started'); pushLog('WARN', 'Device factory reset requested'); } catch (error) { notify(`Reset failed: ${error.message}`); } }

  async function toggleFullscreen() {
    try {
      if (!document.fullscreenElement) { await videoStage.requestFullscreen(); fullscreen = true; try { await screen.orientation?.lock?.('landscape'); } catch (_) {} }
      else { await document.exitFullscreen(); fullscreen = false; try { screen.orientation?.unlock?.(); } catch (_) {} }
    } catch (error) { pushLog('WARN', 'Fullscreen request unavailable', error.message); }
  }

  function resetClientStats() {
    clientStats = Object.fromEntries(Object.keys(clientStats).map(key => [key, { current: 0, min: Infinity, max: 0, samples: [] }]));
    receivedFrames = 0; receivedBytes = 0; renderFps = 0; decodeMs = 0; receiveToRenderMs = 0; captureToRenderMs = NaN; captureToReceiveMs = NaN; clockSyncRttMs = NaN; ackFrames = 0; clientDroppedFrames = 0; lastRenderedSeq = 0; sessionStarted = Date.now(); lastFrameAt = 0; lastRenderAt = 0;
    pushLog('INFO', 'Client metrics reset; device configuration unchanged');
  }

  async function resetLocalDiagnostics() {
    try {
      await clearLocalHistory();
      try { await api('/api/logs/clear', { method: 'POST' }); } catch (error) { pushLog('WARN', 'Could not clear temporary ESP32 log buffer', error.message, false); }
      logs = []; deviceLogs = []; seenDeviceLogKeys = new Set(); lastDeviceLogId = 0; lastDeviceBootId = server.bootId || 0;
      resetClientStats();
      pushLog('INFO', 'Local diagnostic history cleared');
      notify('Diagnostic history cleared; ESP32 configuration unchanged');
    } catch (error) { notify(`Local reset failed: ${error.message}`); pushLog('ERROR', 'Local diagnostics reset failed', error.message); }
  }

  function makeSegments(events) {
    const segments = []; let rows = [], size = 0, index = 1;
    for (const event of events) { const line = JSON.stringify(event); const bytes = line.length + 1; if (rows.length && size + bytes > SEGMENT_LIMIT) { segments.push({ index: index++, bytes: size, events: rows }); rows = []; size = 0; } rows.push(event); size += bytes; }
    if (rows.length) segments.push({ index, bytes: size, events: rows });
    return segments;
  }

  async function buildDiagnosticPackage() {
    const collectionErrors = [];
    let persisted = [];
    try { persisted = await readAllEvents(); } catch (error) { collectionErrors.push(`IndexedDB: ${error.message}`); }
    const merged = new Map();
    for (const event of [...persisted, ...deviceLogs, ...logs]) { const key = event.deviceKey || `${event.source || 'browser'}:${event.timestamp}:${event.message}:${event.detail || ''}`; merged.set(key, event); }
    const combined = [...merged.values()].sort((a, b) => String(a.timestamp).localeCompare(String(b.timestamp)));
    const safeApi = async (path, fallback) => { try { return await api(path); } catch (error) { collectionErrors.push(`${path}: ${error.message}`); return fallback; } };
    const [device, currentStatus, currentConfig] = await Promise.all([
      safeApi('/api/logs', { logs: [], error: 'unavailable' }),
      safeApi('/api/status', server || {}),
      safeApi('/api/config', config || {})
    ]);
    const browserSnapshot = {
      sessionStarted: new Date(sessionStarted).toISOString(), sessionDurationMs: Date.now() - sessionStarted,
      streamState, connected,
      lastReceiveAgeMs: lastFrameAt ? Math.round(performance.now() - lastFrameAt) : null,
      lastRenderAgeMs: lastRenderAt ? Math.round(performance.now() - lastRenderAt) : null,
      receivedFrames, receivedBytes, renderFps, decodeMs, receiveToRenderMs, captureToRenderMs, captureToReceiveMs,
      clockSyncRttMs, deviceClockOffsetMs, clientFrameQueueDepth: clientFrameQueue.length, lastRenderedSeq, ackFrames, clientDroppedFrames, clientStats,
      memory: performance.memory ? { usedJSHeapSize: performance.memory.usedJSHeapSize, totalJSHeapSize: performance.memory.totalJSHeapSize } : null,
      userAgent: navigator.userAgent, viewport: { width: innerWidth, height: innerHeight, devicePixelRatio }, online: navigator.onLine
    };
    const segments = makeSegments(combined);
    return { format: 'echocam-diagnostics-v2', generatedAt: new Date().toISOString(), device: { status: currentStatus, config: currentConfig, deviceLogBuffer: device }, browser: browserSnapshot, collectionErrors, recentBrowserEvents: logs.filter(x => x.source !== 'device').slice(-100), logSummary: { eventCount: combined.length, segmentCount: segments.length, segmentLimitBytes: SEGMENT_LIMIT, segments } };
  }

  async function copyText(text) {
    if (navigator.clipboard && window.isSecureContext) {
      try { await navigator.clipboard.writeText(text); return; } catch (_) {}
    }
    const area = document.createElement('textarea');
    area.value = text; area.setAttribute('readonly', '');
    area.style.position = 'fixed'; area.style.top = '0'; area.style.left = '0';
    area.style.width = '2px'; area.style.height = '2px'; area.style.opacity = '0.01';
    document.body.appendChild(area); area.focus(); area.select(); area.setSelectionRange(0, area.value.length);
    let ok = false; try { ok = document.execCommand('copy'); } finally { area.remove(); }
    if (!ok) throw new Error('Clipboard API unavailable and browser rejected legacy copy');
  }

  async function copyWithFallback(text, successMessage) {
    try { await copyText(text); notify(successMessage); return true; }
    catch (error) {
      clipboardFallbackText = text;
      await tick();
      if (clipboardArea) { clipboardArea.focus(); clipboardArea.select(); clipboardArea.setSelectionRange(0, clipboardArea.value.length); }
      notify('Auto-copy diblokir browser. Tekan Copy lagi atau salin teks yang sudah dipilih.');
      pushLog('WARN', 'Clipboard permission unavailable; manual copy fallback opened', error.message, false);
      return false;
    }
  }

  async function copyAllDiagnostics() {
    try {
      notify('Collecting diagnostics…');
      const pkg = await buildDiagnosticPackage();
      const text = JSON.stringify(pkg, null, 2);
      const copied = await copyWithFallback(text, `Copied ${formatBytes(new Blob([text]).size)} diagnostics`);
      if (copied) pushLog('INFO', 'Complete diagnostic package copied', `events=${pkg.logSummary.eventCount} segments=${pkg.logSummary.segmentCount}`, false);
    } catch (error) { pushLog('ERROR', 'Copy diagnostics failed', error.message); notify(`Copy failed: ${error.message}`); }
  }

  async function copyClipboardFallback() {
    const text = clipboardFallbackText;
    let copied = false;
    try { if (clipboardArea) { clipboardArea.focus(); clipboardArea.select(); clipboardArea.setSelectionRange(0, clipboardArea.value.length); } copied = document.execCommand('copy'); } catch (_) {}
    if (copied) { clipboardFallbackText = ''; notify(`Copied ${formatBytes(new Blob([text]).size)} diagnostics`); return; }
    try { if (navigator.clipboard && window.isSecureContext) { await navigator.clipboard.writeText(text); clipboardFallbackText = ''; notify(`Copied ${formatBytes(new Blob([text]).size)} diagnostics`); return; } } catch (_) {}
    if (clipboardArea) { clipboardArea.focus(); clipboardArea.select(); clipboardArea.setSelectionRange(0, clipboardArea.value.length); }
    notify('Teks tetap dipilih. Gunakan Copy dari menu browser/keyboard.');
  }

  async function copySegment(index) {
    try { const segment = makeSegments(logs).find(s => s.index === index); if (!segment) throw new Error('Segment not found'); await copyWithFallback(JSON.stringify({ session: new Date().toISOString(), segment }, null, 2), `Segment ${index} copied`); }
    catch (error) { notify(`Copy failed: ${error.message}`); pushLog('ERROR', 'Segment copy failed', error.message); }
  }

  async function downloadDiagnostics() {
    try { const pkg = await buildDiagnosticPackage(); const blob = new Blob([JSON.stringify(pkg, null, 2)], { type: 'application/json' }); const url = URL.createObjectURL(blob); const a = document.createElement('a'); a.href = url; a.download = `echocam-diagnostics-${Date.now()}.json`; a.click(); setTimeout(() => URL.revokeObjectURL(url), 1000); notify('Diagnostic package exported'); }
    catch (error) { notify(`Export failed: ${error.message}`); pushLog('ERROR', 'Diagnostic export failed', error.message); }
  }

  function onBrowserError(event) { pushLog('ERROR', 'Browser JavaScript error', `${event.message || 'unknown'} ${event.filename || ''}:${event.lineno || 0}:${event.colno || 0}`); }
  function onUnhandledRejection(event) { pushLog('ERROR', 'Unhandled promise rejection', String(event.reason?.stack || event.reason || 'unknown')); }
  function onOnline() { pushLog('INFO', 'Browser network online event'); if (!ws || ws.readyState === WebSocket.CLOSED) connectWebSocket(); }
  function onOffline() { pushLog('ERROR', 'Browser network offline event'); streamState = 'Offline'; connectionText = 'Offline'; if (ws && ws.readyState === WebSocket.OPEN) ws.close(4002, 'browser offline'); }
  function onFullscreen() { fullscreen = !!document.fullscreenElement; }

  onMount(async () => {
    try { await openDb(); const old = await readAllEvents(); logs = old.slice(-250); deviceLogs = old.filter(x => x.source === 'device').slice(-500); seenDeviceLogKeys = new Set(old.filter(x => x.source === 'device' && x.deviceKey).map(x => x.deviceKey)); lastDeviceLogId = old.filter(x => x.source === 'device').reduce((m, x) => Math.max(m, Number(x.deviceId ?? x.id) || 0), 0); lastDeviceBootId = old.filter(x => x.source === 'device').slice(-1)[0]?.bootId || 0; pushLog('INFO', 'Browser diagnostic store ready', `persisted_events=${old.length}`, false); } catch (error) { pushLog('WARN', 'IndexedDB unavailable; diagnostics will be session-only', error.message, false); }
    connectWebSocket(); await loadConfig(); loadStatus();
    scheduleTimers();
    healthTimer = setInterval(checkStreamHealth, 500);
    if (debugLogging) loadDeviceLogs();
    clientMemory = performance.memory || null;
    window.addEventListener('error', onBrowserError); window.addEventListener('unhandledrejection', onUnhandledRejection); window.addEventListener('online', onOnline); window.addEventListener('offline', onOffline); document.addEventListener('fullscreenchange', onFullscreen);
  });

  onDestroy(() => {
    clearTimeout(reconnectTimer); clearTimeout(toastTimer); clearInterval(statusTimer); clearInterval(healthTimer); clearInterval(deviceLogTimer);
    window.removeEventListener('error', onBrowserError); window.removeEventListener('unhandledrejection', onUnhandledRejection); window.removeEventListener('online', onOnline); window.removeEventListener('offline', onOffline); document.removeEventListener('fullscreenchange', onFullscreen);
    if (ws) { ws.onclose = null; ws.close(); } clientFrameQueue = [];
  });
</script>

<svelte:head>
  <title>ECHO CAM — Live Monitor</title>
  <meta name="theme-color" content="#090d18" />
  <meta name="viewport" content="width=device-width, initial-scale=1, viewport-fit=cover" />
</svelte:head>

<div class="app-shell">
  <header class="topbar">
    <a class="brand" href="/" aria-label="ECHO CAM home"><span class="brand-mark">E</span><span><b>ECHO</b><small>CAM SYSTEM</small></span></a>
    <div class="top-status"><span class:online={streamState === 'Streaming'} class="status-dot"></span><span>{connectionText}</span><span class="divider"></span><span>{server.wifiMode || config.mode || '—'}</span></div>
    <nav class="toolbar" aria-label="Main controls">
      <button class="icon-btn" aria-label="Settings" title="Settings" onclick={() => activeModal = 'settings'}>⚙</button>
      <button class="icon-btn" aria-label="Wi-Fi manager" title="Wi-Fi manager" onclick={() => activeModal = 'wifi'}>⌁</button>
      <button class="icon-btn" aria-label="Diagnostics" title="Diagnostics" onclick={() => activeModal = 'monitor'}>▥</button>
      <button class="icon-btn" aria-label="Logs" title="Logs" onclick={() => activeModal = 'logs'}>≡</button>
    </nav>
  </header>

  <main class="layout" class:compact={!showMore}>
    <section class="main-column">
      <div class="section-heading">
        <div><p class="eyebrow">LIVE CAMERA</p><h1>Camera stream</h1></div>
        <div class="heading-actions">
          <button class="toggle-btn" class:on={debugLogging} onclick={toggleDebugLogging} title="Device metric logging, detailed diagnostics and log polling">{debugLogging ? 'Debug ON' : 'Debug OFF'}</button>
          <button class="toggle-btn" onclick={() => showMore = !showMore}>{showMore ? 'Show less' : 'Show more'}</button>
          <span class:live={streamState === 'Streaming'} class="live-pill"><i></i>{streamState.toUpperCase()}</span>
        </div>
      </div>
      <section class="video-card" bind:this={videoStage}>
        <div class="video-topline"><span>ECHO CAM <small>• {server.resolutionName || config.resolutionName || 'QQVGA'}</small></span><span>{fmt(server.fps,1)} FPS</span></div>
        <div class="video-viewport">
          <canvas bind:this={canvas} aria-label="Live camera video"></canvas>
          {#if streamState !== 'Streaming'}<div class="video-overlay"><span class="loader"></span><b>{streamState === 'Stalled' ? 'Video stream stalled' : streamState === 'Delayed' ? 'Video delayed' : streamState === 'Connected' ? 'Waiting for first frame' : streamState}</b><small>{lastFrameAt ? `Last frame ${((performance.now()-lastFrameAt)/1000).toFixed(1)}s ago` : 'Waiting for camera stream'}</small><button class="secondary-btn" onclick={requestReconnect}>Reconnect</button></div>{/if}
          <button class="fullscreen-btn" aria-label="Toggle fullscreen" title="Fullscreen" onclick={toggleFullscreen}>{fullscreen ? '⤢' : '⛶'}</button>
        </div>
        <div class="video-footer"><span><i class:green={streamState === 'Streaming'} class="tiny-dot"></i>{streamState} · {server.resolutionName || config.resolutionName || 'QQVGA'} · {(server.xclkHz || config.xclkHz || 20000000)/1000000} MHz</span><span>{formatBytes(receivedBytes)} received · {server.droppedFrames??0} dropped</span></div>
      </section>

      <div class="preset-strip">
        <span class="preset-label">PRESET</span>
        {#each presets as p}
          <button class="preset-chip" class:active={activePreset === p.id} disabled={presetBusy} onclick={() => applyPreset(p.id)} title={`${p.resolutionName} · ${p.fps} FPS · quality ${p.quality}`}>{p.label}</button>
        {/each}
        <button class="preset-chip flash" class:on={config.flash} disabled={flashBusy} onclick={toggleFlash} title={`White LED on GPIO 4 at ${config.flashLevel}% duty`}>{config.flash ? `⚡ Flash ${config.flashLevel}%` : '⚡ Flash'}</button>
      </div>
      {#if !presets.length}<p class="helper">The device did not report a preset table; this firmware build may predate it.</p>{/if}

      <div class="quick-grid">
        <article class="metric-card"><span>CAMERA FPS</span><strong>{fmt(server.captureFps ?? 0,1)}</strong><small>Sensor capture rate</small></article>
        <article class="metric-card"><span>STREAM FPS</span><strong>{fmt(server.fps ?? 0,1)}</strong><small>Device send rate</small></article>
        <article class="metric-card"><span>RENDER FPS</span><strong>{fmt(renderFps,1)}</strong><small>Browser draw rate</small></article>
      </div>

      {#if showMore}
      <div class="quick-grid">
        <article class="metric-card"><span>JPEG FRAME</span><strong>{formatBytes(server.jpegBytes)}</strong><small>Last frame payload</small></article>
        <article class="metric-card"><span>CAPTURE TIME</span><strong>{fmt((server.captureUs || 0)/1000,2)}<em>ms</em></strong><small>Camera acquisition</small></article>
        <article class="metric-card"><span>PENDING / CAP</span><strong>{server.pendingFrames??0} / {server.pendingCap??config.pendingCap}</strong><small>In-flight window</small></article>
      </div>

      <section class="panel client-panel">
        <div class="panel-heading"><div><p class="eyebrow">BROWSER TELEMETRY</p><h2>Client performance</h2></div><button class="text-btn" onclick={resetClientStats}>Reset metrics</button></div>
        <div class="metric-table">
          <div class="metric-row"><div><b>Frame interval</b><small>Arrival-to-arrival time</small></div><strong>{fmt(clientStats.frameInterval.current,1)} ms</strong><span>MIN {fmt(clientStats.frameInterval.min,1)} / MAX {fmt(clientStats.frameInterval.max,1)}</span></div>
          <div class="metric-row"><div><b>JPEG decode</b><small>createImageBitmap duration</small></div><strong>{fmt(clientStats.decode.current,2)} ms</strong><span>P95 {fmt(p95('decode'),2)} / MAX {fmt(clientStats.decode.max,2)}</span></div>
          <div class="metric-row"><div><b>Canvas render</b><small>drawImage duration</small></div><strong>{fmt(clientStats.render.current,2)} ms</strong><span>P95 {fmt(p95('render'),2)} / MAX {fmt(clientStats.render.max,2)}</span></div>
          <div class="metric-row"><div><b>Capture → receive (est.)</b><small>Approx. network + transport delay</small></div><strong>{fmt(captureToReceiveMs,1)} ms</strong><span>Clock-sync RTT {fmt(clockSyncRttMs,1)} ms</span></div>
          <div class="metric-row"><div><b>Capture → render (est.)</b><small>Approx. end-to-end frame age</small></div><strong>{fmt(captureToRenderMs,1)} ms</strong><span>Receive→render {fmt(receiveToRenderMs,2)} ms · P95 {fmt(p95('pipeline'),2)} ms · capture-age P95 {fmt(p95('captureAge'),1)} ms</span></div>
          <div class="metric-row"><div><b>Browser render rate</b><small>Successful canvas draws</small></div><strong>{fmt(renderFps,1)} FPS</strong><span>{receivedFrames} received · {ackFrames} ACKed · {clientDroppedFrames} dropped</span></div>
          <div class="metric-row"><div><b>Last render age</b><small>Time since last successful canvas draw</small></div><strong>{lastRenderAt ? fmt(performance.now()-lastRenderAt,0)+' ms' : '—'}</strong><span>Receive age {lastFrameAt?fmt(performance.now()-lastFrameAt,0)+' ms':'—'} · {navigator.onLine ? 'online' : 'offline'}</span></div>
        </div>
      </section>

      <section class="panel live-log-card">
        <div class="panel-heading"><div><p class="eyebrow">EVENT LOG</p><h2>Recent events</h2></div><button class="text-btn" onclick={() => activeModal='logs'}>Open full log</button></div>
        <div class="log-list compact-log">{#each [...deviceLogs,...logs.filter(x=>x.source!=='device')].slice(-12).reverse() as item}<div class="log-line"><time>{item.timestamp?new Date(item.timestamp).toLocaleTimeString():`${(item.ms/1000).toFixed(1)}s`}</time><b class:err={item.level==='ERROR'} class:warn={item.level==='WARN'}>{item.level}</b><span>{item.message}</span></div>{:else}<div class="empty-state">No events yet. Turn on Debug to capture device logs.</div>{/each}</div>
      </section>
      {/if}
    </section>

    {#if showMore}
    <aside class="side-column">
      <section class="panel side-panel"><div class="panel-heading"><div><p class="eyebrow">DEVICE HEALTH</p><h2>ESP32 status</h2></div><span class="health-chip" class:good={server.freeHeap > 40000}>{server.wsConnected ? 'WS OPEN' : 'WS CLOSED'}</span></div>
        <div class="side-stat"><span>Free heap</span><b>{formatBytes(server.freeHeap)}</b></div>
        <div class="side-stat"><span>Minimum free heap</span><b>{formatBytes(server.minFreeHeap)}</b></div>
        <div class="side-stat"><span>Free PSRAM</span><b>{formatBytes(server.freePsram)}</b></div>
        <div class="side-stat"><span>Wi-Fi RSSI</span><b>{server.rssi ? `${server.rssi} dBm` : '—'}</b></div>
        <div class="side-stat"><span>Capture errors</span><b>{server.captureErrors ?? 0}</b></div>
        <div class="side-stat"><span>Send errors</span><b>{server.sendErrors ?? 0}</b></div>
        <div class="side-stat"><span>Pending / queued</span><b>{server.pendingFrames??0} / {server.queuedFrames??0}</b></div>
        <div class="side-stat"><span>Dropped frames</span><b>{server.droppedFrames??0}</b></div>
        <div class="side-stat"><span>Queue allocation errors</span><b>{server.queueAllocErrors??0}</b></div>
        <div class="side-stat"><span>Logger drops</span><b>{server.loggerDrops ?? 0}</b></div>
      </section>
      <section class="panel side-panel"><div class="panel-heading"><div><p class="eyebrow">SESSION</p><h2>Client session</h2></div></div><div class="side-stat"><span>Duration</span><b>{Math.floor((Date.now()-sessionStarted)/60000)} min</b></div><div class="side-stat"><span>Frames received</span><b>{receivedFrames}</b></div><div class="side-stat"><span>Data received</span><b>{formatBytes(receivedBytes)}</b></div><div class="side-stat"><span>Device uptime</span><b>{server.uptimeSec ? `${Math.floor(server.uptimeSec/60)} min` : '—'}</b></div></section>
      <section class="panel side-panel action-panel"><p class="eyebrow">QUICK ACTIONS</p><button class="action-btn" onclick={() => activeModal='settings'}>⚙ <span>Camera settings</span><b>›</b></button><button class="action-btn" onclick={() => activeModal='wifi'}>⌁ <span>Wi-Fi manager</span><b>›</b></button><button class="action-btn" onclick={() => activeModal='monitor'}>▥ <span>Full diagnostics</span><b>›</b></button><button class="primary-btn full" onclick={copyAllDiagnostics}>Copy all diagnostics</button></section>
    </aside>
    {/if}
  </main>

  {#if activeModal}
    <div class="modal-backdrop" role="presentation" onclick={(e) => { if(e.target===e.currentTarget)activeModal=''; }}>
      <section class="modal" role="dialog" aria-modal="true" aria-label="ECHO CAM controls">
        <header class="modal-header"><div><p class="eyebrow">DEVICE CONTROL</p><h2>{activeModal==='settings'?'Settings':activeModal==='wifi'?'Wi-Fi manager':activeModal==='monitor'?'Diagnostics':'System logs'}</h2></div><button class="close-btn" aria-label="Close" onclick={() => activeModal=''}>×</button></header>
        {#if activeModal==='settings'}
          <div class="tabs"><button class:active={settingsTab==='camera'} onclick={() => settingsTab='camera'}>Camera</button><button class:active={settingsTab==='streaming'} onclick={() => settingsTab='streaming'}>Streaming</button><button class:active={settingsTab==='network'} onclick={() => settingsTab='network'}>Network</button><button class:active={settingsTab==='system'} onclick={() => settingsTab='system'}>System</button></div>
          {#if settingsTab==='camera'}
            <div class="form-stack">
              <label>Target frame rate <b>{config.fps} FPS</b><input type="range" min="1" max="60" step="1" bind:value={config.fps}/></label>
              <label>JPEG quality <b>{config.quality} <small>(0 = highest quality, 63 = lowest)</small></b><input type="range" min="0" max="63" step="1" bind:value={config.quality}/></label>
              <label>Resolution<select bind:value={config.resolution}><option value={0}>QQVGA · 160×120</option><option value={1}>QCIF · 176×144</option><option value={2}>HQVGA · 240×176</option><option value={3}>QVGA · 320×240</option><option value={4}>CIF · 400×296</option><option value={5}>HVGA · 480×320</option><option value={6}>VGA · 640×480</option><option value={7}>SVGA · 800×600</option><option value={8}>XGA · 1024×768</option><option value={9}>HD · 1280×720</option><option value={10}>SXGA · 1280×1024</option><option value={11}>UXGA · 1600×1200</option></select></label>
              <label>Camera clock (XCLK)<select bind:value={config.xclkHz}>{#each xclkOptions as hz}<option value={hz}>{(hz/1000000).toFixed(hz % 1000000 ? 1 : 0)} MHz{hz === 24000000 ? ' · recommended' : ''}</option>{/each}</select><small>Higher clock raises the capture ceiling and the power draw. Changing it restarts the camera, so the video blinks for about a second.</small>{#if server.effectiveXclkHz && config.xclkHz && server.effectiveXclkHz !== config.xclkHz}<small class="warn-text">Sensor did not lock at {(config.xclkHz/1000000).toFixed(0)} MHz and fell back to {(server.effectiveXclkHz/1000000).toFixed(0)} MHz. That is the clock actually running.</small>{/if}</label>
              <label>Preset<p class="helper">Use the preset buttons under the video. They run on the device, so the picture and the saved settings change together.</p></label>
              <label>Brightness <b>{config.brightness}</b><input type="range" min="-2" max="2" step="1" bind:value={config.brightness}/></label>
              <label>Contrast <b>{config.contrast}</b><input type="range" min="-2" max="2" step="1" bind:value={config.contrast}/></label>
              <label>Saturation <b>{config.saturation}</b><input type="range" min="-2" max="2" step="1" bind:value={config.saturation}/></label>
              <label>Gain ceiling<select bind:value={config.gainCeiling}>{#each gainLabels as label, i}<option value={i}>{label}{i === 4 ? ' · recommended indoors' : ''}</option>{/each}</select><small>The most the sensor may amplify. A higher ceiling brightens a dim room and adds grain; 32X is the value that matched the dim-room look.</small></label>
              <label>AE level <b>{config.aeLevel}</b><input type="range" min="-2" max="2" step="1" bind:value={config.aeLevel}/><small>Shifts the auto-exposure target. Negative darkens the picture, positive brightens it.</small></label>
              <label>White LED flash<p class="inline-row"><button class="toggle-btn" class:on={config.flash} disabled={flashBusy} onclick={toggleFlash}>{config.flash ? `On · ${config.flashLevel}%` : 'Off'}</button><input type="range" min="0" max="100" step="5" value={config.flashLevel} disabled={flashBusy} onchange={(e)=>setFlashLevel(e.currentTarget.value)}/></p><small>GPIO 4 white LED. The command applies at once; the level slider sets the duty, so the LED stays dimmer than a full-brightness burst.</small></label>
              <label>AEC2<p class="inline-row"><button class="toggle-btn" class:on={config.aec2} onclick={()=>{config.aec2 = !config.aec2}}>{config.aec2 ? 'On' : 'Off'}</button></p><small>Second exposure algorithm. Off matched the friend's sketch and holds a steadier brightness in low light.</small></label>
              <div class="check-grid"><label><input type="checkbox" bind:checked={config.awb}/> Auto white balance</label><label><input type="checkbox" bind:checked={config.agc}/> Auto gain</label><label><input type="checkbox" bind:checked={config.aec}/> Auto exposure</label><label><input type="checkbox" bind:checked={config.hmirror}/> Horizontal mirror</label><label><input type="checkbox" bind:checked={config.vflip}/> Vertical flip</label></div>
              <p class="helper">FPS is a target, not a guaranteed sensor rate. High resolution/FPS combinations may exceed camera, PSRAM, Wi-Fi or browser limits. Live metric shows the real captured and sent rate.</p>
              <button class="secondary-btn full" disabled={saving} onclick={restoreCameraDefaults}>Restore camera defaults</button>
            </div>
          {:else if settingsTab==='streaming'}
            <div class="form-stack">
              <label>Frame queue strategy<select bind:value={config.streamMode}><option value="latest">Drop / Latest Frame (recommended)</option><option value="fifo">Buffer / FIFO (preserve order)</option></select><small>Latest Frame replaces an unsent stale frame. FIFO keeps a bounded queue in order.</small></label>
              <label>Maximum in-flight frames<select bind:value={config.pendingCap}><option value={1}>1 frame · lowest latency</option><option value={2}>2 frames</option><option value={4}>4 frames</option><option value={8}>8 frames · more buffering</option></select><small>Application-level send window. The browser ACKs each frame only after decode and canvas render.</small></label>
              <div class="info-box"><b>Default: Latest Frame · 1 frame · ACK Flow Control</b><br/>ESP32 will not keep sending unlimited frames. When the send window is full, Latest Frame keeps only the newest unsent frame. FIFO preserves order in a bounded queue. ACK flow control remains enabled in both modes.</div>
            </div>
          {:else if settingsTab==='network'}
            <div class="form-stack"><label>Default mode on boot<select bind:value={config.bootMode}><option value="AP">AP · ESP32-CAM hotspot</option><option value="STA">STA · saved Wi-Fi router</option></select></label><div class="info-box">Current mode: <b>{server.wifiMode || config.mode}</b><br/>Wi-Fi scan temporarily uses radio time and may affect video throughput.</div><button class="secondary-btn" onclick={() => activeModal='wifi'}>Open Wi-Fi manager</button></div>
          {:else}
            <div class="form-stack"><div class="side-stat"><span>Camera clock</span><b>{server.xclkHz || 20000000} Hz</b></div><div class="side-stat"><span>Free heap</span><b>{formatBytes(server.freeHeap)}</b></div><div class="side-stat"><span>Free PSRAM</span><b>{formatBytes(server.freePsram)}</b></div><button class="danger-btn" onclick={() => rebootConfirm=true}>Restart device</button><button class="danger-btn" onclick={() => factoryConfirm=true}>Factory reset device</button><p class="helper">Factory reset clears ESP32 Preferences, including saved Wi-Fi and camera configuration. It does not clear browser diagnostics.</p></div>
          {/if}
          <footer class="modal-footer"><button class="secondary-btn" onclick={() => activeModal=''}>Close</button>{#if settingsTab!=='system'}<button class="primary-btn" disabled={saving} onclick={saveSettings}>{saving?'Saving…':'Save settings'}</button>{/if}</footer>
        {:else if activeModal==='wifi'}
          <div class="form-stack"><div class="wifi-head"><p>Scan nearby 2.4 GHz networks and connect the camera to a router.</p><button class="secondary-btn" disabled={scanning} onclick={scanWifi}>{scanning?'Scanning…':'↻ Scan'}</button></div><p class="helper">{wifiMessage||'Select a network or enter its SSID manually.'}</p><div class="network-list">{#each wifiNetworks as net}<button class:selected={wifiSsid===net.ssid} class="network-item" onclick={() => wifiSsid=net.ssid}><span><b>{net.ssid||'(Hidden SSID)'}</b><small>CH {net.channel} · {net.secure?'Secured':'Open'}</small></span><strong>{net.rssi} dBm</strong></button>{:else}<div class="empty-state">No scan results yet.</div>{/each}</div><label>Network name (SSID)<input bind:value={wifiSsid} placeholder="Wi-Fi SSID" autocomplete="off"/></label><label>Password<input type="password" bind:value={wifiPass} placeholder="Wi-Fi password" autocomplete="new-password"/></label><button class="primary-btn full" disabled={connectingWifi||!wifiSsid.trim()} onclick={connectWifi}>{connectingWifi?'Sending…':'Save credentials & connect'}</button></div>
        {:else if activeModal==='monitor'}
          <div class="tabs"><button class:active={!showDetails} onclick={() => showDetails=false}>Overview</button><button class:active={showDetails} onclick={() => showDetails=true}>Detailed</button></div>
          <div class="diagnostic-grid"><div><small>Camera / stream FPS</small><b>{fmt(server.captureFps??0,2)} / {fmt(server.fps??0,2)}</b></div><div><small>Browser render FPS</small><b>{fmt(renderFps,2)}</b></div><div><small>In-flight / cap</small><b>{server.pendingFrames??0} / {server.pendingCap??config.pendingCap}</b></div><div><small>ESP32 app queue</small><b>{server.queuedFrames??0}</b></div><div><small>Device frame drops</small><b>{server.droppedFrames??0}</b></div><div><small>Latest replaced / FIFO full</small><b>{server.droppedLatestReplaced??0} / {server.droppedFifoFull??0}</b></div><div><small>Send rejected / alloc</small><b>{server.droppedSendRejected??0} / {server.droppedAlloc??0}</b></div><div><small>Browser queue</small><b>{clientFrameQueue.length}</b></div><div><small>Capture → receive est.</small><b>{fmt(captureToReceiveMs,1)} ms</b></div><div><small>Capture → render est.</small><b>{fmt(captureToRenderMs,1)} ms</b></div><div><small>Last render age</small><b>{lastRenderAt?fmt(performance.now()-lastRenderAt,0)+' ms':'—'}</b></div><div><small>Send errors / no mem</small><b>{server.sendErrors??0} / {server.sendNoMemErrors??0}</b></div><div><small>Largest internal block</small><b>{formatBytes(server.largestInternalBlock)}</b></div><div><small>ACK timeouts</small><b>{server.ackTimeouts??0}</b></div><div><small>Last ACK age</small><b>{fmt(server.lastAckAgeMs,0)} ms</b></div><div><small>Last ACK sequence</small><b>{server.lastAckSeq??0}</b></div><div><small>ACKed frames</small><b>{ackFrames}</b></div></div>
          <div class="log-toggle"><label><input type="checkbox" checked={debugLogging} onchange={(e)=>setDebugLogging(e.currentTarget.checked)}/> Debug logging (device metrics + detailed diagnostics + log polling)</label><button class="text-btn" onclick={loadDeviceLogs}>Fetch device logs</button></div>
          <div class="log-toggle"><span>Terminal metric batch</span><select value={config.metricBatch} onchange={(e)=>setMetricBatch(Number(e.currentTarget.value))} class="metric-select"><option value={1}>Batch 1</option><option value={2}>Batch 2</option><option value={5}>Batch 5</option><option value={10}>Batch 10</option></select></div>
          <p class="helper">One switch turns the whole debug channel on or off. When it is off the ESP32 stops the serial [METRIC] block and per-frame TRACE output, and the browser stops polling device logs, so nothing runs in the background. Batch groups that many 1-second samples per printed line. Important events (connect, warning, error) are always captured.</p>
          {#if showDetails}<pre class="sample-dump">frame intervals ms: {clientStats.frameInterval.samples.join(', ')||'—'}
decode ms: {clientStats.decode.samples.join(', ')||'—'}
render ms: {clientStats.render.samples.join(', ')||'—'}
frame bytes: {clientStats.bytes.samples.join(', ')||'—'}
received={receivedFrames} rendered_seq={lastRenderedSeq} acked={ackFrames} browser_queue={clientFrameQueue.length} device_pending={server.pendingFrames??0} device_queue={server.queuedFrames??0} device_dropped={server.droppedFrames??0} capture_to_receive_est_ms={fmt(captureToReceiveMs,1)} capture_to_render_est_ms={fmt(captureToRenderMs,1)} clock_sync_rtt_ms={fmt(clockSyncRttMs,1)} last_render_age_ms={lastRenderAt?Math.round(performance.now()-lastRenderAt):'never'}</pre>{/if}
          <div class="diagnostic-actions"><button class="primary-btn" onclick={copyAllDiagnostics}>Copy all diagnostics</button><button class="secondary-btn" onclick={downloadDiagnostics}>Export JSON</button><button class="danger-btn" onclick={resetLocalDiagnostics}>Reset local diagnostics</button></div>
          <div class="segment-list">{#each makeSegments(logs).slice(-8) as segment}<div class="side-stat"><span>Browser segment {segment.index} · {formatBytes(segment.bytes)}</span><button class="text-btn" onclick={() => copySegment(segment.index)}>Copy</button></div>{/each}</div>
        {:else if activeModal==='logs'}
          <div class="log-controls"><label><input type="checkbox" checked={debugLogging} onchange={(e)=>setDebugLogging(e.currentTarget.checked)}/> Debug logging</label><label><input type="checkbox" bind:checked={showDetails}/> Verbose console output</label><div><button class="text-btn" onclick={loadDeviceLogs}>Fetch device</button><button class="text-btn" onclick={downloadDiagnostics}>Export all</button><button class="text-btn" onclick={resetLocalDiagnostics}>Reset local</button></div></div>
          <div class="log-list">{#each [...deviceLogs,...logs.filter(x=>x.source!=='device')].slice(-150).reverse() as item}<div class="log-line"><time>{item.timestamp?new Date(item.timestamp).toLocaleTimeString():`${(item.ms/1000).toFixed(1)}s`}</time><b class:err={item.level==='ERROR'} class:warn={item.level==='WARN'}>{item.level}</b><span>{item.message}</span>{#if item.detail}<small>{item.detail}</small>{/if}</div>{:else}<div class="empty-state">No diagnostic events recorded.</div>{/each}</div>
          <button class="primary-btn full" onclick={copyAllDiagnostics}>Copy all diagnostics for AI</button>
        {/if}
      </section>
    </div>
  {/if}
  {#if clipboardFallbackText}
    <div class="modal-backdrop confirm-layer" role="presentation">
      <section class="modal clipboard-modal" role="dialog" aria-modal="true" aria-label="Copy diagnostics fallback">
        <header class="modal-header"><div><p class="eyebrow">CLIPBOARD FALLBACK</p><h2>Salin diagnostics</h2></div><button class="close-btn" aria-label="Close" onclick={() => clipboardFallbackText=''}>×</button></header>
        <p class="helper">Browser tidak mengizinkan copy otomatis dari halaman HTTP. Tekan tombol Copy di bawah. Kalau masih ditolak, teks sudah dipilih—gunakan Copy dari menu browser atau keyboard.</p>
        <textarea class="clipboard-area" bind:this={clipboardArea} readonly value={clipboardFallbackText}></textarea>
        <div class="modal-footer"><button class="secondary-btn" onclick={() => clipboardFallbackText=''}>Close</button><button class="primary-btn" onclick={copyClipboardFallback}>Copy diagnostics</button></div>
      </section>
    </div>
  {/if}
  {#if rebootConfirm}<div class="modal-backdrop confirm-layer"><section class="confirm-card" role="alertdialog" aria-modal="true"><h2>Restart ESP32-CAM?</h2><p>The current stream will disconnect while the device reboots.</p><div class="modal-footer"><button class="secondary-btn" onclick={() => rebootConfirm=false}>Cancel</button><button class="danger-btn" onclick={rebootDevice}>Restart</button></div></section></div>{/if}
  {#if factoryConfirm}<div class="modal-backdrop confirm-layer"><section class="confirm-card" role="alertdialog" aria-modal="true"><h2>Factory reset device?</h2><p>This clears ESP32 configuration and saved Wi-Fi credentials. Browser diagnostic history remains untouched.</p><div class="modal-footer"><button class="secondary-btn" onclick={() => factoryConfirm=false}>Cancel</button><button class="danger-btn" onclick={factoryReset}>Erase & restart</button></div></section></div>{/if}
  {#if toast}<div class="toast">{toast}</div>{/if}
</div>

<style>
  :global(*){box-sizing:border-box} :global(body){margin:0;background:#090d18;color:#e8edf7;font-family:Inter,ui-sans-serif,system-ui,-apple-system,BlinkMacSystemFont,"Segoe UI",sans-serif} :global(button),:global(input),:global(select){font:inherit} :global(button){cursor:pointer}
  .app-shell{min-height:100vh;background:radial-gradient(ellipse at 50% -20%,#1b2a46 0,#0b1220 42%,#090d18 76%);padding-bottom:40px}.topbar{height:68px;padding:0 clamp(16px,4vw,56px);display:flex;align-items:center;gap:28px;border-bottom:1px solid #ffffff12;background:#0a1020dd;backdrop-filter:blur(18px);position:sticky;top:0;z-index:10}.brand{display:flex;align-items:center;gap:10px;color:#f7f9ff;text-decoration:none;letter-spacing:.08em}.brand-mark{width:34px;height:34px;border-radius:11px;display:grid;place-items:center;background:linear-gradient(135deg,#4f9cfb,#7357e8);font-weight:900}.brand b{display:block;font-size:14px}.brand small{display:block;font-size:9px;color:#7f91ad;letter-spacing:.2em;margin-top:2px}.top-status{display:flex;align-items:center;gap:9px;color:#9baac1;font-size:12px;margin-right:auto}.status-dot,.tiny-dot{width:7px;height:7px;border-radius:50%;background:#e35e69;display:inline-block}.status-dot.online,.tiny-dot.green{background:#42d69a;box-shadow:0 0 10px #42d69a77}.divider{height:14px;width:1px;background:#ffffff22;margin:0 4px}.toolbar{display:flex;gap:8px}.icon-btn,.close-btn{border:1px solid #ffffff16;background:#ffffff08;color:#b9c7dc;border-radius:11px;width:38px;height:38px;font-size:18px}.icon-btn:hover,.close-btn:hover{background:#ffffff16;color:white}.layout{max-width:1500px;margin:0 auto;padding:32px clamp(16px,4vw,56px);display:grid;grid-template-columns:minmax(0,1fr) 310px;gap:22px}.main-column,.side-column{min-width:0}.section-heading,.panel-heading{display:flex;justify-content:space-between;align-items:center;gap:14px}.section-heading{margin:0 0 17px}.eyebrow{font-size:9px;font-weight:800;letter-spacing:.2em;color:#7790b5;margin:0 0 6px}.section-heading h1{font-size:23px;margin:0;letter-spacing:-.04em}.live-pill,.health-chip{font-size:10px;font-weight:800;letter-spacing:.1em;border:1px solid #ffffff1c;padding:7px 10px;border-radius:30px;color:#9baac1}.live-pill i{width:6px;height:6px;background:#e35e69;border-radius:50%;display:inline-block;margin-right:7px}.live-pill.live{color:#61e3ae;border-color:#42d69a55}.live-pill.live i{background:#42d69a;box-shadow:0 0 9px #42d69a}.video-card,.panel,.metric-card{background:linear-gradient(145deg,#151f32,#101827);border:1px solid #ffffff12;border-radius:18px;box-shadow:0 14px 44px #0003}.video-card{overflow:hidden}.video-topline,.video-footer{height:42px;padding:0 16px;display:flex;align-items:center;justify-content:space-between;color:#9aabc4;font-size:11px}.video-topline{border-bottom:1px solid #ffffff0d}.video-topline span:first-child{font-weight:800;letter-spacing:.08em;color:#dce6f7}.video-topline small{font-weight:500;color:#8293ad}.video-viewport{position:relative;width:100%;aspect-ratio:4/3;max-height:72vh;background:#03060b;display:grid;place-items:center;overflow:hidden}.video-viewport canvas{display:block;position:absolute;inset:0;width:100%;height:100%;object-fit:contain}.video-overlay{position:absolute;inset:0;display:flex;align-items:center;justify-content:center;flex-direction:column;gap:9px;background:#050912b8;color:#d8e4f5}.video-overlay small{color:#8293ad;font-size:11px}.loader{width:23px;height:23px;border:2px solid #ffffff22;border-top-color:#67a9ff;border-radius:50%;animation:spin .8s linear infinite}@keyframes spin{to{transform:rotate(360deg)}}.fullscreen-btn{position:absolute;right:13px;bottom:13px;border:1px solid #ffffff33;background:#080d18b8;color:white;width:39px;height:39px;border-radius:11px;font-size:20px}.video-footer{border-top:1px solid #ffffff0d;color:#8293ad}.video-footer span{display:flex;align-items:center;gap:8px}.quick-grid{display:grid;grid-template-columns:repeat(3,minmax(0,1fr));gap:11px;margin:16px 0}.metric-card{padding:15px}.metric-card span{display:block;color:#8293ad;font-size:9px;font-weight:800;letter-spacing:.12em}.metric-card strong{display:block;font-size:23px;letter-spacing:-.04em;margin:7px 0 3px;color:#f3f6fc}.metric-card em{font-size:12px;font-style:normal;color:#8495ae;margin-left:3px}.metric-card small{color:#72839d;font-size:10px}.panel{padding:18px;margin-bottom:14px}.panel-heading{margin-bottom:12px}.panel-heading h2{font-size:15px;margin:0}.text-btn{background:none;border:0;color:#79b3ff;font-size:11px;padding:6px}.metric-table{display:grid}.metric-row{display:grid;grid-template-columns:minmax(120px,1fr) 100px minmax(150px,1.2fr);gap:12px;align-items:center;padding:12px 0;border-top:1px solid #ffffff0c}.metric-row div b,.metric-row strong{font-size:12px}.metric-row div small{display:block;color:#71839d;font-size:10px;margin-top:3px}.metric-row strong{font-variant-numeric:tabular-nums;color:#e9f0fc}.metric-row>span{font-size:9px;color:#71839d;text-align:right;font-variant-numeric:tabular-nums}.side-column{padding-top:52px}.side-panel{padding:17px}.health-chip{color:#61e3ae;border-color:#42d69a55}.side-stat{display:flex;justify-content:space-between;align-items:center;gap:12px;padding:10px 0;border-top:1px solid #ffffff0c;font-size:11px;color:#8d9eb7}.side-stat b{color:#e4ecf8;font-size:11px;font-variant-numeric:tabular-nums}.action-panel{padding:17px}.action-btn{width:100%;display:flex;align-items:center;gap:12px;padding:12px 2px;background:none;border:0;border-top:1px solid #ffffff0c;color:#91a4bf;text-align:left}.action-btn span{flex:1;color:#dbe5f4;font-size:12px}.action-btn b{font-size:20px;color:#6e82a0;font-weight:400}.modal-backdrop{position:fixed;inset:0;background:#020611c9;backdrop-filter:blur(8px);z-index:30;display:grid;place-items:center;padding:16px}.modal{width:min(100%,560px);max-height:min(88dvh,850px);overflow:auto;background:#111b2c;border:1px solid #ffffff1c;border-radius:20px;box-shadow:0 30px 100px #0009;padding:20px}.modal-header{display:flex;justify-content:space-between;align-items:center;margin-bottom:16px}.modal-header h2,.confirm-card h2{font-size:20px;margin:0;letter-spacing:-.03em}.close-btn{font-size:24px}.tabs{display:flex;gap:5px;padding:4px;background:#080f1c;border-radius:11px;margin-bottom:17px}.tabs button{flex:1;border:0;border-radius:8px;padding:10px;background:transparent;color:#8394ae;font-size:11px}.tabs button.active{background:#263b5c;color:#ddecff}.form-stack{display:grid;gap:17px}.form-stack label{display:grid;gap:9px;color:#aebdd2;font-size:11px}.form-stack label>b{color:#e8f0fc;font-size:12px}.form-stack label small{font-size:10px;color:#8495ad;font-weight:400}.form-stack input:not([type=range]),.form-stack select{width:100%;padding:12px 13px;border:1px solid #ffffff1c;border-radius:10px;background:#0a1220;color:#e6eefb;outline:none}.form-stack input:focus,.form-stack select:focus{border-color:#5a9ff4}.form-stack input[type=range]{width:100%;accent-color:#5a9ff4}.helper{font-size:10px;line-height:1.6;color:#7f91aa;margin:0}.info-box{padding:13px;border:1px solid #4b9bff33;background:#17305255;border-radius:11px;color:#9bb1ce;font-size:11px;line-height:1.8}.info-box b{color:#e8f2ff}.modal-footer{display:flex;justify-content:flex-end;gap:9px;margin-top:20px;padding-top:15px;border-top:1px solid #ffffff12}.primary-btn,.secondary-btn,.danger-btn{border:1px solid transparent;border-radius:10px;padding:10px 14px;font-size:11px;font-weight:700}.primary-btn{background:#438be8;color:white}.primary-btn:disabled{opacity:.5;cursor:wait}.secondary-btn{background:#ffffff0c;border-color:#ffffff18;color:#bdcbe0}.danger-btn{background:#7b2b39;color:#ffe4e8}.full{width:100%}.wifi-head{display:flex;justify-content:space-between;align-items:center;gap:10px}.wifi-head p{font-size:11px;color:#91a2bb;line-height:1.5}.network-list{max-height:190px;overflow:auto;border:1px solid #ffffff17;border-radius:10px}.network-item{width:100%;display:flex;justify-content:space-between;align-items:center;padding:11px 12px;background:transparent;border:0;border-bottom:1px solid #ffffff0c;color:#dce6f4;text-align:left}.network-item.selected{background:#24436a88}.network-item span b,.network-item span small{display:block}.network-item span b{font-size:11px}.network-item span small{font-size:9px;color:#8193ac;margin-top:4px}.network-item strong{font-size:10px;color:#8ebcff}.empty-state{padding:22px;text-align:center;color:#7789a4;font-size:11px}.diagnostic-grid{display:grid;grid-template-columns:repeat(3,1fr);gap:9px}.diagnostic-grid>div{padding:12px;background:#0a1322;border:1px solid #ffffff10;border-radius:10px}.diagnostic-grid small{display:block;color:#8395af;font-size:9px}.diagnostic-grid b{display:block;font-size:17px;margin-top:7px;font-variant-numeric:tabular-nums}.log-toggle,.log-controls{display:flex;justify-content:space-between;align-items:center;gap:10px;margin-top:16px;color:#9aabc3;font-size:10px;flex-wrap:wrap}.log-toggle label,.log-controls label{display:flex;align-items:center;gap:8px}.log-toggle input,.log-controls input{accent-color:#559af0}.metric-select{background:#0a1220;color:#e6eefb;border:1px solid #ffffff1c;border-radius:8px;padding:6px 10px;font-size:11px}.clipboard-area{width:100%;height:min(48dvh,420px);margin-top:12px;padding:12px;resize:vertical;background:#070d17;border:1px solid #ffffff22;border-radius:10px;color:#dce8f8;font:10px/1.5 ui-monospace,monospace;white-space:pre;overflow:auto;user-select:text}.sample-dump{white-space:pre-wrap;overflow-wrap:anywhere;max-height:160px;overflow:auto;background:#070d17;border:1px solid #ffffff12;padding:12px;border-radius:10px;color:#8fe2b7;font-size:9px;line-height:1.6}.log-controls{margin:0 0 12px}.log-controls>div{display:flex;gap:8px;flex-wrap:wrap}.log-list{max-height:55vh;overflow:auto;border:1px solid #ffffff12;border-radius:10px}.log-line{display:grid;grid-template-columns:70px 48px 1fr;gap:8px;padding:9px 10px;border-bottom:1px solid #ffffff0b;font-size:10px}.log-line time{color:#7386a2;font-variant-numeric:tabular-nums}.log-line b{color:#72b4ff;font-size:9px}.log-line b.err{color:#ff7785}.log-line b.warn{color:#ffc66f}.log-line span{color:#d2deef}.log-line small{grid-column:3;color:#8092ac;overflow-wrap:anywhere}.confirm-layer{z-index:40}.confirm-card{width:min(100%,370px);background:#152033;border:1px solid #ffffff20;border-radius:17px;padding:22px}.confirm-card p{color:#91a2bb;font-size:12px;line-height:1.6}.toast{position:fixed;bottom:22px;left:50%;transform:translateX(-50%);z-index:50;padding:11px 16px;border:1px solid #ffffff22;border-radius:12px;background:#1c2b42;color:#eaf2ff;font-size:11px;box-shadow:0 10px 40px #0008}
  :global(:fullscreen) .video-viewport,:global(.video-card:fullscreen) .video-viewport{height:100dvh;max-height:none;aspect-ratio:auto}.video-card:fullscreen{width:100vw;height:100dvh;border:0;border-radius:0;background:#000;display:flex;flex-direction:column}.video-card:fullscreen .video-topline,.video-card:fullscreen .video-footer{display:none}.video-card:fullscreen .video-viewport{flex:1;width:100%;height:100%;max-height:none;aspect-ratio:auto}.video-card:fullscreen canvas{width:100%;height:100%;object-fit:contain}
  @media(max-width:1050px){.layout{grid-template-columns:minmax(0,1fr) 270px}.quick-grid{grid-template-columns:repeat(3,minmax(0,1fr))}}
  @media(max-width:760px){.topbar{height:60px;gap:12px}.top-status{font-size:10px}.toolbar{gap:5px}.icon-btn{width:34px;height:34px}.layout{display:block;padding-top:22px}.side-column{padding-top:14px;display:grid;grid-template-columns:1fr 1fr;gap:10px}.side-panel{margin:0}.action-panel{grid-column:1/-1}.section-heading h1{font-size:20px}.video-viewport{aspect-ratio:4/3;max-height:62vh}.quick-grid{grid-template-columns:repeat(2,minmax(0,1fr))}.metric-row{grid-template-columns:minmax(0,1fr) 82px}.metric-row>span{grid-column:1/-1;text-align:left}.diagnostic-grid{grid-template-columns:repeat(2,1fr)}}
  @media(max-width:430px){.brand small{display:none}.top-status .divider,.top-status span:last-child{display:none}.quick-grid{gap:8px}.metric-card{padding:12px}.metric-card strong{font-size:20px}.side-column{grid-template-columns:1fr}.action-panel{grid-column:auto}.video-topline,.video-footer{padding:0 11px}.modal{padding:16px;border-radius:16px}.log-line{grid-template-columns:58px 42px 1fr;gap:5px}.log-line small{grid-column:1/-1}.section-heading{margin-bottom:12px}}
  .check-grid{display:grid;grid-template-columns:1fr 1fr;gap:10px;padding:12px;background:#0a1322;border:1px solid #ffffff10;border-radius:10px}.check-grid label{display:flex;align-items:center;gap:8px;color:#aebdd2;font-size:11px}.check-grid input{accent-color:#559af0}.diagnostic-actions{display:grid;grid-template-columns:1fr 1fr;gap:8px;margin-top:14px}.diagnostic-actions .danger-btn{grid-column:1/-1}.segment-list{margin-top:12px;max-height:180px;overflow:auto}.segment-list .side-stat{padding:7px 0}.video-overlay .secondary-btn{margin-top:5px}.video-overlay{z-index:2}.video-viewport canvas{background:#03060b}
  @media(max-width:760px){.topbar{padding-left:12px;padding-right:12px}.layout{padding:14px 12px 28px}.video-viewport{aspect-ratio:4/3;max-height:58dvh}.quick-grid{grid-template-columns:repeat(2,minmax(0,1fr))}.side-column{display:grid;grid-template-columns:1fr 1fr;gap:9px}.side-panel{min-width:0;padding:13px}.action-panel{grid-column:1/-1}.modal-backdrop{padding:0;align-items:end}.modal{width:100%;max-height:92dvh;border-radius:20px 20px 0 0;padding:16px 14px calc(16px + env(safe-area-inset-bottom))}.diagnostic-grid{grid-template-columns:repeat(2,minmax(0,1fr))}.log-controls{align-items:flex-start;flex-direction:column}.log-controls>div{flex-wrap:wrap}.modal-footer{position:sticky;bottom:-16px;background:#111b2c;padding-bottom:env(safe-area-inset-bottom)}}
  @media(max-width:430px){.topbar{gap:8px}.brand-mark{width:30px;height:30px}.brand b{font-size:12px}.toolbar{gap:4px}.icon-btn{width:32px;height:32px}.top-status{gap:6px;font-size:9px}.section-heading h1{font-size:19px}.video-topline,.video-footer{font-size:9px;padding:0 9px}.metric-card{padding:11px}.metric-card strong{font-size:19px}.metric-card small{font-size:9px}.side-column{grid-template-columns:1fr}.action-panel{grid-column:auto}.check-grid{grid-template-columns:1fr}.diagnostic-actions{grid-template-columns:1fr}.diagnostic-actions .danger-btn{grid-column:auto}.log-line{grid-template-columns:55px 42px 1fr;gap:5px}.log-line small{grid-column:1/-1}}
  .heading-actions{display:flex;align-items:center;gap:7px;flex-wrap:wrap;justify-content:flex-end}
  .toggle-btn{border:1px solid #ffffff1c;background:#ffffff0a;color:#b9c7dc;border-radius:10px;padding:8px 11px;font-size:11px;font-weight:700;white-space:nowrap}
  .toggle-btn:hover{background:#ffffff16;color:#fff}
  .toggle-btn.on{background:#1f4d3a;border-color:#42d69a66;color:#7ff0c0}
  .layout.compact{grid-template-columns:minmax(0,1fr)}
  .live-log-card{margin-top:14px}
  .compact-log{max-height:230px}
  .log-toggle>span{color:#9aabc3;font-size:10px}
  .warn-text{color:#ffc66f !important}
  .preset-strip{display:flex;align-items:center;gap:7px;flex-wrap:wrap;margin:12px 0 0}
  .preset-label{font-size:9px;font-weight:800;letter-spacing:.18em;color:#7790b5;margin-right:2px}
  .preset-chip{border:1px solid #ffffff1c;background:#ffffff0a;color:#c3d0e4;border-radius:9px;padding:7px 11px;font-size:11px;font-weight:700}
  .preset-chip:hover:not(:disabled){background:#ffffff18;color:#fff}
  .preset-chip:disabled{opacity:.5;cursor:wait}
  .preset-chip.active{background:#24436a;border-color:#5a9ff4aa;color:#ddecff}
  .preset-chip.flash{border-color:#ffc66f44;color:#ffd79a}
  .preset-chip.flash.on{background:#5a3b12;border-color:#ffb34788;color:#ffe3b0}
  .inline-row{display:flex;align-items:center;gap:9px;margin:0}
  .inline-row input[type=range]{flex:1;min-width:0}
</style>
