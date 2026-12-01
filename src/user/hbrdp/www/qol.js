/* src/user/hbrdp/www/qol.js — HBRDP QoL client: Clipboard Sync, Dynamic Resize, TLS Trust UI. */
(function () {
  'use strict';

  const app = window.__hbrdpApp;
  if (!app) return;

  const metrics = app.metrics;

  /* ---- Locked Contract B QoL Wire Constants ---- */
  const OP_CLIPBOARD = 0x18;
  const OP_CLIENT_RESIZE = 0x19;

  const CLIP_FMT_UTF8 = 0;
  const CLIP_SEL_CLIPBOARD = 0;
  const CLIP_MAX_BYTES = 65536;

  const RESIZE_MIN_W = 320;
  const RESIZE_MIN_H = 200;
  const RESIZE_FLAG_AUTO = 1 << 0;
  const RESIZE_STATUS_NAMES = ['ok', 'clamped', 'unsupported', 'failed'];

  const SCAP_CLIPBOARD = 1 << 4;
  const SCAP_RESIZE = 1 << 5;

  const PRESETS = [
    [1920, 1080],
    [1600, 900],
    [1440, 900],
    [1366, 768],
    [1280, 800],
    [1280, 720],
    [1024, 768],
    [800, 600],
  ];

  /* ---- Extend Shared Metrics ---- */
  metrics.maxWidth = 1920;
  metrics.maxHeight = 1080;
  metrics.resizeCount = 0;
  metrics.lastResizeStatus = '';
  metrics.autoResize = false;
  metrics.clipboardRxCount = 0;
  metrics.clipboardTxCount = 0;
  metrics.lastClipboardText = '';
  metrics.tlsEnabled = false;
  metrics.tlsMode = '';
  metrics.tlsHttpsPort = 0;
  metrics.tlsCaSha256 = '';
  metrics.tlsSans = [];

  /* ---- DOM Refs ---- */
  const dom = {
    resSelect: document.getElementById('qol-res-select'),
    btnClipboard: document.getElementById('btn-clipboard'),
    clipDrawer: document.getElementById('qol-clip-drawer'),
    clipStatus: document.getElementById('qol-clip-status'),
    clipClose: document.getElementById('qol-clip-close'),
    clipText: document.getElementById('qol-clip-text'),
    clipSend: document.getElementById('qol-clip-send'),
    clipCopy: document.getElementById('qol-clip-copy'),
    clipPull: document.getElementById('qol-clip-pull'),
    clipAuto: document.getElementById('qol-clip-auto'),
    tlsModal: document.getElementById('qol-tls-modal'),
    tlsClose: document.getElementById('qol-tls-close'),
    tlsProtoBadge: document.getElementById('qol-tls-proto-badge'),
    tlsSummary: document.getElementById('qol-tls-summary'),
    tlsMode: document.getElementById('qol-tls-mode'),
    tlsPort: document.getElementById('qol-tls-port'),
    tlsCaFp: document.getElementById('qol-tls-ca-fp'),
    tlsLeafFp: document.getElementById('qol-tls-leaf-fp'),
    tlsValid: document.getElementById('qol-tls-valid'),
    tlsSans: document.getElementById('qol-tls-sans'),
    caDownload: document.getElementById('qol-ca-download'),
    httpsSwitch: document.getElementById('qol-https-switch'),
    tlsCmd: document.getElementById('qol-tls-cmd'),
    tlsCopyCmd: document.getElementById('qol-tls-copy-cmd'),
    tlsCopyMsg: document.getElementById('qol-tls-copy-msg'),
    tlsOpenBtns: document.querySelectorAll('.qol-tls-open'),
  };

  /* ---- State ---- */
  const textEncoder = new TextEncoder();
  const textDecoder = new TextDecoder('utf-8');

  let clipSeqTx = 0;
  let lastSyncedText = null;
  let lastBrowserClipText = null;
  let autoClipSync = true;
  let clipSyncBusy = false;

  let curDesktopW = 1280;
  let curDesktopH = 720;
  let maxDesktopW = 1920;
  let maxDesktopH = 1080;
  let resizeReqId = 0;
  let autoResize = false;
  let autoResizeTimer = null;

  let tlsInfo = null;

  /* ---- Clipboard Sync ---- */
  function setClipStatus(msg) {
    if (dom.clipStatus) dom.clipStatus.textContent = msg;
  }

  function encodeUtf8Clamped(str) {
    let bytes = textEncoder.encode(str);
    if (bytes.byteLength <= CLIP_MAX_BYTES) return bytes;
    let end = CLIP_MAX_BYTES;
    /* Avoid splitting a UTF-8 continuation sequence (10xxxxxx). */
    while (end > 0 && (bytes[end] & 0xC0) === 0x80) end -= 1;
    return bytes.subarray(0, end);
  }

  function sendClipboard(text, selection = CLIP_SEL_CLIPBOARD, force = false) {
    if (!app.isConnected()) return false;
    const str = typeof text === 'string' ? text : '';
    if (!force && str === lastSyncedText) return false;

    const utf8 = encodeUtf8Clamped(str);
    const buf = new ArrayBuffer(12 + utf8.byteLength);
    const dv = new DataView(buf);
    clipSeqTx = (clipSeqTx + 1) >>> 0;
    dv.setUint8(0, OP_CLIPBOARD);
    dv.setUint8(1, CLIP_FMT_UTF8);
    dv.setUint8(2, selection & 0xFF);
    dv.setUint8(3, 0);
    dv.setUint32(4, clipSeqTx, true);
    dv.setUint32(8, utf8.byteLength, true);
    new Uint8Array(buf, 12).set(utf8);

    if (!app.sendBinary(buf)) return false;
    lastSyncedText = str;
    metrics.clipboardTxCount += 1;
    metrics.lastClipboardText = str;
    if (dom.clipText && document.activeElement !== dom.clipText) {
      dom.clipText.value = str;
    }
    setClipStatus(`Sent ${utf8.byteLength} B`);
    if (dom.btnClipboard) dom.btnClipboard.classList.remove('badge-notify');
    return true;
  }

  async function canSilentReadClipboard() {
    if (!window.isSecureContext || !navigator.clipboard || typeof navigator.clipboard.readText !== 'function') {
      return false;
    }
    if (!navigator.permissions || typeof navigator.permissions.query !== 'function') {
      return false;
    }
    try {
      const st = await navigator.permissions.query({ name: 'clipboard-read' });
      return st && st.state === 'granted';
    } catch (_e) {
      return false;
    }
  }

  async function syncClipboardFromBrowser(requireSilentPermission) {
    if (clipSyncBusy || !app.isConnected()) return false;
    if (!window.isSecureContext || !navigator.clipboard || typeof navigator.clipboard.readText !== 'function') {
      if (!requireSilentPermission) setClipStatus('HTTPS required for auto-read');
      return false;
    }
    if (requireSilentPermission) {
      const allowed = await canSilentReadClipboard();
      if (!allowed) return false;
    }
    clipSyncBusy = true;
    try {
      const text = await navigator.clipboard.readText();
      if (typeof text !== 'string') return false;
      const prevBrowser = lastBrowserClipText;
      lastBrowserClipText = text;
      if (requireSilentPermission) {
        if (text === prevBrowser) return false;
        if (text.length === 0) return false;
        if (prevBrowser === null && (metrics.clipboardTxCount > 0 || metrics.clipboardRxCount > 0)) {
          return false;
        }
      }
      if (text !== lastSyncedText) {
        return sendClipboard(text, CLIP_SEL_CLIPBOARD, false);
      }
      if (!requireSilentPermission) setClipStatus('Up to date');
      return false;
    } catch (_e) {
      if (!requireSilentPermission) setClipStatus('Clipboard read blocked');
      return false;
    } finally {
      clipSyncBusy = false;
    }
  }

  async function copyRemoteToBrowser(text) {
    const val = typeof text === 'string' ? text : (dom.clipText ? dom.clipText.value : metrics.lastClipboardText);
    if (window.isSecureContext && navigator.clipboard && typeof navigator.clipboard.writeText === 'function') {
      try {
        await navigator.clipboard.writeText(val);
        lastBrowserClipText = val;
        setClipStatus(`Copied ${val.length} ch`);
        if (dom.btnClipboard) dom.btnClipboard.classList.remove('badge-notify');
        return true;
      } catch (_e) {
        /* Fallback below when unfocused or denied */
      }
    }
    if (dom.clipText) {
      dom.clipText.value = val;
      dom.clipText.focus();
      dom.clipText.select();
      try {
        if (document.execCommand && document.execCommand('copy')) {
          setClipStatus(`Copied ${val.length} ch`);
          if (dom.btnClipboard) dom.btnClipboard.classList.remove('badge-notify');
          return true;
        }
      } catch (_e) {}
    }
    return false;
  }

  function onServerClipboard(_hdr, payload) {
    if (!payload || payload.byteLength < 8) return;
    const textBytes = payload.subarray(8);
    const text = textDecoder.decode(textBytes);

    lastSyncedText = text;
    metrics.clipboardRxCount += 1;
    metrics.lastClipboardText = text;

    if (dom.clipText && document.activeElement !== dom.clipText) {
      dom.clipText.value = text;
    }
    setClipStatus(`Recv ${textBytes.byteLength} B`);

    if (autoClipSync && window.isSecureContext && navigator.clipboard && typeof navigator.clipboard.writeText === 'function') {
      navigator.clipboard.writeText(text).then(() => {
        lastBrowserClipText = text;
        setClipStatus(`Synced ${textBytes.byteLength} B`);
        if (dom.btnClipboard) dom.btnClipboard.classList.remove('badge-notify');
      }).catch(() => {
        if (dom.btnClipboard) dom.btnClipboard.classList.add('badge-notify');
      });
    } else if (dom.btnClipboard) {
      dom.btnClipboard.classList.add('badge-notify');
    }
  }

  function openClipboardDrawer(open) {
    if (!dom.clipDrawer) return;
    const next = typeof open === 'boolean' ? open : dom.clipDrawer.classList.contains('hidden');
    dom.clipDrawer.classList.toggle('hidden', !next);
    if (dom.btnClipboard) {
      dom.btnClipboard.classList.toggle('active', next);
      if (next) dom.btnClipboard.classList.remove('badge-notify');
    }
    if (next && dom.clipText) {
      if (metrics.lastClipboardText && !dom.clipText.value) {
        dom.clipText.value = metrics.lastClipboardText;
      }
      dom.clipText.focus();
    } else if (!next) {
      app.returnFocusToCanvas();
    }
  }

  /* ---- Dynamic Resolution Resize ---- */
  function clampEven(val, minV, maxV) {
    let v = Math.round(Number(val) || 0);
    if (v < minV) v = minV;
    if (v > maxV) v = maxV;
    v = v & ~1;
    if (v < minV) v = minV;
    return v;
  }

  function rebuildResolutionOptions() {
    const sel = dom.resSelect;
    if (!sel) return;

    const curKey = `${curDesktopW}x${curDesktopH}`;
    sel.innerHTML = '';

    const optAuto = document.createElement('option');
    optAuto.value = 'auto';
    optAuto.textContent = 'Fit Window (Auto)';
    sel.appendChild(optAuto);

    let hasCur = false;
    for (const [w, h] of PRESETS) {
      if (w > maxDesktopW || h > maxDesktopH) continue;
      const key = `${w}x${h}`;
      const opt = document.createElement('option');
      opt.value = key;
      opt.textContent = key;
      sel.appendChild(opt);
      if (key === curKey) hasCur = true;
    }

    if (!hasCur && curDesktopW >= RESIZE_MIN_W && curDesktopH >= RESIZE_MIN_H) {
      const opt = document.createElement('option');
      opt.value = curKey;
      opt.textContent = `${curKey} (Custom)`;
      sel.appendChild(opt);
    }

    sel.value = autoResize ? 'auto' : curKey;
  }

  function requestResize(width, height, isAuto = false) {
    if (!app.isConnected()) return false;
    const w = clampEven(width, RESIZE_MIN_W, maxDesktopW);
    const h = clampEven(height, RESIZE_MIN_H, maxDesktopH);
    resizeReqId = (resizeReqId + 1) & 0xFFFF;
    if (resizeReqId === 0) resizeReqId = 1;

    const buf = new ArrayBuffer(8);
    const dv = new DataView(buf);
    dv.setUint8(0, OP_CLIENT_RESIZE);
    dv.setUint8(1, isAuto ? RESIZE_FLAG_AUTO : 0);
    dv.setUint16(2, resizeReqId, true);
    dv.setUint16(4, w, true);
    dv.setUint16(6, h, true);
    return app.sendBinary(buf);
  }

  function scheduleAutoFitResize(immediate = false) {
    if (!autoResize || !app.isConnected() || metrics.authState !== 'authenticated') return;
    if (autoResizeTimer) {
      clearTimeout(autoResizeTimer);
      autoResizeTimer = null;
    }
    const run = () => {
      autoResizeTimer = null;
      if (!autoResize || !app.isConnected()) return;
      const targetW = clampEven(window.innerWidth || 1280, RESIZE_MIN_W, maxDesktopW);
      const targetH = clampEven(window.innerHeight || 720, RESIZE_MIN_H, maxDesktopH);
      if (targetW === curDesktopW && targetH === curDesktopH) return;
      requestResize(targetW, targetH, true);
    };
    if (immediate) run();
    else autoResizeTimer = setTimeout(run, 350);
  }

  function setAutoFit(enabled) {
    autoResize = Boolean(enabled);
    metrics.autoResize = autoResize;
    if (!autoResize && autoResizeTimer) {
      clearTimeout(autoResizeTimer);
      autoResizeTimer = null;
    }
    rebuildResolutionOptions();
    if (autoResize) scheduleAutoFitResize(true);
  }

  function onDisplayResize(_hdr, payload) {
    if (!payload || payload.byteLength < 12) return;
    const dv = new DataView(payload.buffer, payload.byteOffset, payload.byteLength);
    const reqId = dv.getUint16(0, true);
    const status = dv.getUint8(2);
    const w = dv.getUint16(4, true);
    const h = dv.getUint16(6, true);
    const mw = dv.getUint16(8, true);
    const mh = dv.getUint16(10, true);

    const prevW = curDesktopW;
    const prevH = curDesktopH;
    if (mw >= RESIZE_MIN_W) {
      maxDesktopW = mw;
      metrics.maxWidth = mw;
    }
    if (mh >= RESIZE_MIN_H) {
      maxDesktopH = mh;
      metrics.maxHeight = mh;
    }
    if (w >= RESIZE_MIN_W && h >= RESIZE_MIN_H) {
      curDesktopW = w;
      curDesktopH = h;
    }

    metrics.lastResizeStatus = RESIZE_STATUS_NAMES[status] || `code-${status}`;
    if (reqId !== 0 || prevW !== curDesktopW || prevH !== curDesktopH) {
      if (status === 0 || status === 1) {
        metrics.resizeCount += 1;
      }
    }
    rebuildResolutionOptions();
  }

  /* ---- TLS Provisioning Info & Modal ---- */
  function renderTlsModal() {
    const isHttps = window.location.protocol === 'https:';
    if (dom.tlsProtoBadge) {
      dom.tlsProtoBadge.textContent = isHttps ? 'HTTPS SECURE' : 'HTTP (INSECURE)';
      dom.tlsProtoBadge.classList.toggle('tls-ok', isHttps);
      dom.tlsProtoBadge.classList.toggle('tls-warn', !isHttps);
    }

    if (!tlsInfo) {
      if (dom.tlsSummary) dom.tlsSummary.textContent = 'TLS metadata unavailable.';
      return;
    }

    if (dom.tlsSummary) {
      if (isHttps) {
        dom.tlsSummary.textContent =
          'Connected over HTTPS. Trusting the HobbyOS Local Root CA once removes browser warnings across reboots and IP changes.';
      } else if (tlsInfo.enabled && tlsInfo.https_port > 0) {
        dom.tlsSummary.textContent =
          'Currently using plain HTTP. Download and trust the Local Root CA, then switch to HTTPS to enable WebCodecs hardware H.264 and seamless Clipboard sync.';
      } else {
        dom.tlsSummary.textContent = 'HTTPS is disabled on this daemon instance (--https-port 0).';
      }
    }

    if (dom.tlsMode) dom.tlsMode.textContent = tlsInfo.mode || '-';
    if (dom.tlsPort) dom.tlsPort.textContent = tlsInfo.https_port ? `:${tlsInfo.https_port}` : 'disabled';
    if (dom.tlsCaFp) dom.tlsCaFp.textContent = tlsInfo.ca_sha256 || 'N/A (custom leaf without CA)';
    if (dom.tlsLeafFp) dom.tlsLeafFp.textContent = tlsInfo.leaf_sha256 || '-';
    if (dom.tlsValid) {
      dom.tlsValid.textContent = (tlsInfo.not_before && tlsInfo.not_after)
        ? `${tlsInfo.not_before} -> ${tlsInfo.not_after}` : '-';
    }

    if (dom.tlsSans) {
      dom.tlsSans.innerHTML = '';
      const sans = Array.isArray(tlsInfo.sans) ? tlsInfo.sans : [];
      for (const s of sans) {
        const chip = document.createElement('span');
        chip.className = 'qol-san-chip mono';
        chip.textContent = s;
        dom.tlsSans.appendChild(chip);
      }
    }

    if (dom.caDownload) {
      dom.caDownload.classList.toggle('hidden', !tlsInfo.ca_available);
    }

    if (dom.httpsSwitch) {
      if (!isHttps && tlsInfo.enabled && tlsInfo.https_port > 0) {
        const host = window.location.hostname || 'localhost';
        const hostFmt = host.includes(':') ? `[${host}]` : host;
        dom.httpsSwitch.href = `https://${hostFmt}:${tlsInfo.https_port}${window.location.pathname}`;
        dom.httpsSwitch.textContent = `Switch to HTTPS (:${tlsInfo.https_port})`;
        dom.httpsSwitch.classList.remove('hidden');
      } else {
        dom.httpsSwitch.classList.add('hidden');
      }
    }
  }

  async function fetchTlsInfo() {
    try {
      const resp = await fetch('/api/tls/info', { cache: 'no-store' });
      if (!resp.ok) return null;
      const data = await resp.json();
      tlsInfo = data;
      metrics.tlsEnabled = Boolean(data.enabled);
      metrics.tlsMode = data.mode || '';
      metrics.tlsHttpsPort = Number(data.https_port || 0);
      metrics.tlsCaSha256 = data.ca_sha256 || '';
      metrics.tlsSans = Array.isArray(data.sans) ? data.sans : [];
      renderTlsModal();
      return data;
    } catch (_e) {
      return null;
    }
  }

  function openTlsModal(open) {
    if (!dom.tlsModal) return;
    const next = typeof open === 'boolean' ? open : dom.tlsModal.classList.contains('hidden');
    dom.tlsModal.classList.toggle('hidden', !next);
    if (next) {
      if (!tlsInfo) fetchTlsInfo();
      else renderTlsModal();
      if (dom.tlsClose) dom.tlsClose.focus({ preventScroll: true });
    } else if (metrics.authState === 'authenticated') {
      app.returnFocusToCanvas();
    }
  }

  /* ---- Wire Event Listeners ---- */
  if (dom.resSelect) {
    dom.resSelect.addEventListener('change', (e) => {
      const val = e.target.value;
      if (val === 'auto') {
        setAutoFit(true);
      } else {
        autoResize = false;
        metrics.autoResize = false;
        const parts = val.split('x');
        if (parts.length === 2) {
          requestResize(parseInt(parts[0], 10), parseInt(parts[1], 10), false);
        }
      }
      app.returnFocusToCanvas(e.currentTarget);
    });
  }

  if (dom.btnClipboard) {
    dom.btnClipboard.addEventListener('click', () => openClipboardDrawer());
  }
  if (dom.clipClose) {
    dom.clipClose.addEventListener('click', () => openClipboardDrawer(false));
  }
  if (dom.clipSend) {
    dom.clipSend.addEventListener('click', () => {
      const val = dom.clipText ? dom.clipText.value : '';
      sendClipboard(val, CLIP_SEL_CLIPBOARD, true);
    });
  }
  if (dom.clipCopy) {
    dom.clipCopy.addEventListener('click', () => {
      copyRemoteToBrowser(dom.clipText ? dom.clipText.value : metrics.lastClipboardText);
    });
  }
  if (dom.clipPull) {
    dom.clipPull.addEventListener('click', () => {
      syncClipboardFromBrowser(false);
    });
  }
  if (dom.clipAuto) {
    dom.clipAuto.addEventListener('change', (e) => {
      autoClipSync = Boolean(e.target.checked);
    });
  }

  for (const btn of dom.tlsOpenBtns) {
    btn.addEventListener('click', () => openTlsModal(true));
  }
  if (dom.tlsClose) {
    dom.tlsClose.addEventListener('click', () => openTlsModal(false));
  }
  if (dom.tlsModal) {
    dom.tlsModal.addEventListener('click', (e) => {
      if (e.target === dom.tlsModal) openTlsModal(false);
    });
  }
  if (dom.tlsCopyCmd) {
    dom.tlsCopyCmd.addEventListener('click', async () => {
      const cmd = dom.tlsCmd ? dom.tlsCmd.textContent : '';
      let ok = false;
      if (window.isSecureContext && navigator.clipboard && navigator.clipboard.writeText) {
        try {
          await navigator.clipboard.writeText(cmd);
          ok = true;
        } catch (_e) {}
      }
      if (dom.tlsCopyMsg) {
        dom.tlsCopyMsg.textContent = ok ? 'Copied!' : 'Select command above to copy';
        setTimeout(() => {
          if (dom.tlsCopyMsg) dom.tlsCopyMsg.textContent = '';
        }, 2500);
      }
    });
  }

  /* Shortcuts & Focus / Resize Sync */
  window.addEventListener('keydown', (e) => {
    if (e.code === 'Escape') {
      if (dom.tlsModal && !dom.tlsModal.classList.contains('hidden')) {
        e.preventDefault();
        openTlsModal(false);
      } else if (dom.clipDrawer && !dom.clipDrawer.classList.contains('hidden') &&
                 document.activeElement !== app.el.canvas) {
        e.preventDefault();
        openClipboardDrawer(false);
      }
    }
  }, true);

  window.addEventListener('focus', () => {
    if (autoClipSync && metrics.authState === 'authenticated') {
      syncClipboardFromBrowser(true);
    }
  });

  if (app.el.canvas) {
    app.el.canvas.addEventListener('pointerenter', () => {
      if (autoClipSync && metrics.authState === 'authenticated') {
        syncClipboardFromBrowser(true);
      }
    });
  }

  window.addEventListener('paste', (e) => {
    if (metrics.authState !== 'authenticated') return;
    if (document.activeElement !== app.el.canvas) return;
    const text = e.clipboardData && e.clipboardData.getData('text/plain');
    if (typeof text === 'string' && text.length > 0) {
      sendClipboard(text, CLIP_SEL_CLIPBOARD, false);
    }
  });

  window.addEventListener('resize', () => scheduleAutoFitResize(false));
  document.addEventListener('fullscreenchange', () => scheduleAutoFitResize(false));

  /* ---- Register Hooks with app.js & Public Test API ---- */
  window.__hbrdpQolHooks = {
    onHelloAck(hdr, serverCaps) {
      if (hdr.width >= RESIZE_MIN_W && hdr.height >= RESIZE_MIN_H) {
        curDesktopW = hdr.width;
        curDesktopH = hdr.height;
      }
      if (dom.resSelect) {
        dom.resSelect.disabled = (serverCaps & SCAP_RESIZE) === 0;
      }
      if (dom.btnClipboard) {
        dom.btnClipboard.disabled = (serverCaps & SCAP_CLIPBOARD) === 0;
      }
      rebuildResolutionOptions();
      if (autoResize) scheduleAutoFitResize(false);
    },
    onClipboard: onServerClipboard,
    onDisplayResize,
    onWsState(connected) {
      if (connected && autoClipSync) {
        syncClipboardFromBrowser(true);
      }
    },
  };

  window.__hbrdpQol = {
    sendClipboard: (text, sel = 0) => sendClipboard(text, sel, true),
    requestResize,
    setAutoFit,
    syncClipboardFromBrowser: () => syncClipboardFromBrowser(false),
    copyRemoteToBrowser,
    openClipboardDrawer,
    openTlsModal,
    getTlsInfo: () => tlsInfo,
    refreshTlsInfo: fetchTlsInfo,
  };

  rebuildResolutionOptions();
  fetchTlsInfo();
})();
