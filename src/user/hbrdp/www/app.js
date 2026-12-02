(function () {
  'use strict';

  /* ---- Locked Contract B Wire Constants ---- */
  const MSG_VIDEO_FRAME = 1;
  const MSG_HELLO_ACK = 2;
  const MSG_PONG = 3;
  const MSG_STATS = 4;
  const MSG_AUDIO_FRAME = 5;
  const MSG_CLIPBOARD = 6;
  const MSG_DISPLAY_RESIZE = 7;

  const CODEC_AUTO = 0;
  const CODEC_H264 = 1;
  const CODEC_MJPEG = 2;

  const FLAG_KEYFRAME = 1 << 0;
  const FLAG_IS_3D = 1 << 1;
  const FLAG_PARTIAL = 1 << 2;
  const FLAG_ZERO_COPY = 1 << 3;

  const OP_CLIENT_HELLO = 0x10;
  const OP_KEY_EVENT = 0x11;
  const OP_MOUSE_ABS = 0x12;
  const OP_MOUSE_REL = 0x13;
  const OP_MOUSE_BTN = 0x14;
  const OP_REQUEST_KEYFRAME = 0x15;
  const OP_PING = 0x16;
  const OP_AUDIO_CTL = 0x17;

  const CAP_WEBCODECS = 1 << 0;
  const CAP_WASM_SIMD = 1 << 1;
  const CAP_AUDIO_OPUS = 1 << 2;
  const CAP_AUDIO_PCM = 1 << 3;
  const CAP_CLIPBOARD = 1 << 4;
  const CAP_RESIZE = 1 << 5;
  const CAP_DIRTY_RECTS = 1 << 6;
  const AUDIO_CTL_ENABLE = 1 << 0;

  const ABS_MAX = 32767;

  /* ---- Full KeyboardEvent.code -> Linux evdev KEY_* table ---- */
  const CODE_TO_EVDEV = {
    Escape: 1,
    Digit1: 2, Digit2: 3, Digit3: 4, Digit4: 5, Digit5: 6,
    Digit6: 7, Digit7: 8, Digit8: 9, Digit9: 10, Digit0: 11,
    Minus: 12, Equal: 13, Backspace: 14, Tab: 15,
    KeyQ: 16, KeyW: 17, KeyE: 18, KeyR: 19, KeyT: 20,
    KeyY: 21, KeyU: 22, KeyI: 23, KeyO: 24, KeyP: 25,
    BracketLeft: 26, BracketRight: 27, Enter: 28, ControlLeft: 29,
    KeyA: 30, KeyS: 31, KeyD: 32, KeyF: 33, KeyG: 34,
    KeyH: 35, KeyJ: 36, KeyK: 37, KeyL: 38,
    Semicolon: 39, Quote: 40, Backquote: 41, ShiftLeft: 42, Backslash: 43,
    KeyZ: 44, KeyX: 45, KeyC: 46, KeyV: 47, KeyB: 48,
    KeyN: 49, KeyM: 50, Comma: 51, Period: 52, Slash: 53,
    ShiftRight: 54, NumpadMultiply: 55, AltLeft: 56, Space: 57, CapsLock: 58,
    F1: 59, F2: 60, F3: 61, F4: 62, F5: 63,
    F6: 64, F7: 65, F8: 66, F9: 67, F10: 68,
    NumLock: 69, ScrollLock: 70,
    Numpad7: 71, Numpad8: 72, Numpad9: 73, NumpadSubtract: 74,
    Numpad4: 75, Numpad5: 76, Numpad6: 77, NumpadAdd: 78,
    Numpad1: 79, Numpad2: 80, Numpad3: 81, Numpad0: 82, NumpadDecimal: 83,
    IntlBackslash: 86, F11: 87, F12: 88,
    NumpadEnter: 96, ControlRight: 97, NumpadDivide: 98, PrintScreen: 99, AltRight: 100,
    Home: 102, ArrowUp: 103, PageUp: 104, ArrowLeft: 105, ArrowRight: 106,
    End: 107, ArrowDown: 108, PageDown: 109, Insert: 110, Delete: 111,
    Pause: 119, MetaLeft: 125, MetaRight: 126, ContextMenu: 127,
  };

  function mouseButtonToEvdev(btn) {
    switch (btn) {
      case 0: return 0x110; /* BTN_LEFT */
      case 1: return 0x112; /* BTN_MIDDLE */
      case 2: return 0x111; /* BTN_RIGHT */
      case 3: return 0x113; /* BTN_SIDE */
      case 4: return 0x114; /* BTN_EXTRA */
      default: return 0;
    }
  }

  /* ---- DOM Refs ---- */
  const el = {
    screenLoading: document.getElementById('screen-loading'),
    loadingError: document.getElementById('loading-error'),
    screenSetup: document.getElementById('screen-setup'),
    setupForm: document.getElementById('setup-form'),
    setupUsername: document.getElementById('setup-username'),
    setupPassword: document.getElementById('setup-password'),
    setupConfirm: document.getElementById('setup-confirm'),
    setupError: document.getElementById('setup-error'),
    setupSubmit: document.getElementById('setup-submit'),
    screenLogin: document.getElementById('screen-login'),
    loginForm: document.getElementById('login-form'),
    loginUsername: document.getElementById('login-username'),
    loginPassword: document.getElementById('login-password'),
    loginError: document.getElementById('login-error'),
    loginSubmit: document.getElementById('login-submit'),
    screenDesktop: document.getElementById('screen-desktop'),
    viewportContainer: document.getElementById('viewport-container'),
    canvas: document.getElementById('desktop-canvas'),
    hud: document.getElementById('hud'),
    hudToggle: document.getElementById('hud-toggle'),
    hudDot: document.getElementById('hud-dot'),
    hudMiniFps: document.getElementById('hud-mini-fps'),
    hudStatus: document.getElementById('hud-status'),
    hudEngine: document.getElementById('hud-engine'),
    hudCodec: document.getElementById('hud-codec'),
    hudFps: document.getElementById('hud-fps'),
    hudDecode: document.getElementById('hud-decode'),
    hudRtt: document.getElementById('hud-rtt'),
    hudBitrate: document.getElementById('hud-bitrate'),
    hudRes: document.getElementById('hud-res'),
    hudAudio: document.getElementById('hud-audio'),
    btnAudioMute: document.getElementById('btn-audio-mute'),
    audioVolume: document.getElementById('audio-volume'),
    btnPointerLock: document.getElementById('btn-pointer-lock'),
    btnFullscreen: document.getElementById('btn-fullscreen'),
    btnCodecToggle: document.getElementById('btn-codec-toggle'),
    btnEngineToggle: document.getElementById('btn-engine-toggle'),
    btnKeyframe: document.getElementById('btn-keyframe'),
    btnLogout: document.getElementById('btn-logout'),
  };

  /* ---- Metrics Exposed for Automated Verification ---- */
  const metrics = {
    framesRendered: 0,
    clientFps: 0,
    uniqueFrameFps: 0,
    decodeMs: 0,
    rttMs: 0,
    bitrateMbps: 0,
    codec: 'none',
    decoderEngine: 'none',
    authState: 'loading',
    inputEventsSent: 0,
    lastFrameSeq: 0,
    width: 0,
    height: 0,
    wsConnected: false,
    serverFps: 0,
    encodeMs: 0,
    droppedFrames: 0,
    partialFrames: 0,
    zeroCopyFrames: 0,
    serverCaps: 0,
    /* Audio telemetry (Contract B) */
    audioCodec: 'none',
    audioState: 'idle',
    audioSampleRate: 0,
    audioChannels: 0,
    audioPacketsRx: 0,
    audioFramesDecoded: 0,
    audioFramesPlayed: 0,
    audioBufferMs: 0,
    audioUnderruns: 0,
    audioOverruns: 0,
    audioBitrateKbps: 0,
    audioRmsDb: -100,
    audioPeakHz: 0,
    audioMuted: false,
    audioVolume: 1.0,
  };
  window.__hbrdpMetrics = metrics;

  /* ---- WebGL2 Unified Renderer (RGBA + YUV420->RGB + Zero-Stall Unique-Frame Probe) ---- */
  function fnvStrided(buf) {
    let h = 2166136261 >>> 0;
    const len = buf.length;
    const step = Math.max(1, (len / 8192) | 0);
    for (let i = 0; i < len; i += step) {
      h ^= buf[i];
      h = Math.imul(h, 16777619) >>> 0;
    }
    return h;
  }

  class DesktopRenderer {
    constructor(canvas) {
      this.canvas = canvas;
      this.streamW = 1280;
      this.streamH = 720;
      this.gl = null;
      this.ctx2d = null;
      this.progRgba = null;
      this.progYuv = null;
      this.texRgba = null;
      this.texY = null;
      this.texU = null;
      this.texV = null;
      this.vao = null;
      this.yuvAllocatedW = 0;
      this.yuvAllocatedH = 0;
      this.rgbaAllocatedW = 0;
      this.rgbaAllocatedH = 0;

      /* Throttled fallback async VideoFrame.copyTo() probe (unused when frameSig provided) */
      this.probeBusy = false;
      this.probeBuf = null;
      this.lastProbeMs = 0;
      this.lastProbeHash = 0;
      this.onUniqueFrame = null;
      this.onViewportChanged = null;

      this._initContext();
    }

    _initContext() {
      const gl = this.canvas.getContext('webgl2', {
        alpha: false,
        antialias: false,
        depth: false,
        stencil: false,
        preserveDrawingBuffer: true,
        powerPreference: 'high-performance',
      });

      if (!gl) {
        this.ctx2d = this.canvas.getContext('2d', { alpha: false });
        return;
      }

      this.gl = gl;
      const vsSrc = `#version 300 es
        const vec2 pos[4] = vec2[4](
          vec2(-1.0, -1.0), vec2(1.0, -1.0),
          vec2(-1.0,  1.0), vec2(1.0,  1.0)
        );
        const vec2 uv[4] = vec2[4](
          vec2(0.0, 1.0), vec2(1.0, 1.0),
          vec2(0.0, 0.0), vec2(1.0, 0.0)
        );
        out vec2 vUv;
        void main() {
          gl_Position = vec4(pos[gl_VertexID], 0.0, 1.0);
          vUv = uv[gl_VertexID];
        }`;

      const fsRgba = `#version 300 es
        precision mediump float;
        uniform sampler2D uTex;
        in vec2 vUv;
        out vec4 fragColor;
        void main() {
          fragColor = texture(uTex, vUv);
        }`;

      const fsYuv = `#version 300 es
        precision mediump float;
        uniform sampler2D uTexY;
        uniform sampler2D uTexU;
        uniform sampler2D uTexV;
        in vec2 vUv;
        out vec4 fragColor;
        void main() {
          /* Full-range JFIF YCbCr (0..1) -> RGB */
          float y = texture(uTexY, vUv).r;
          float u = texture(uTexU, vUv).r - 0.5;
          float v = texture(uTexV, vUv).r - 0.5;
          float r = y + 1.402000 * v;
          float g = y - 0.344136 * u - 0.714136 * v;
          float b = y + 1.772000 * u;
          fragColor = vec4(clamp(vec3(r, g, b), 0.0, 1.0), 1.0);
        }`;

      this.progRgba = this._createProgram(vsSrc, fsRgba);
      this.progYuv = this._createProgram(vsSrc, fsYuv);

      this.vao = gl.createVertexArray();
      gl.bindVertexArray(this.vao);

      this.texRgba = this._createTexture(gl.RGBA);
      this.texY = this._createTexture(gl.R8);
      this.texU = this._createTexture(gl.R8);
      this.texV = this._createTexture(gl.R8);

      gl.useProgram(this.progRgba);
      gl.uniform1i(gl.getUniformLocation(this.progRgba, 'uTex'), 0);

      gl.useProgram(this.progYuv);
      gl.uniform1i(gl.getUniformLocation(this.progYuv, 'uTexY'), 0);
      gl.uniform1i(gl.getUniformLocation(this.progYuv, 'uTexU'), 1);
      gl.uniform1i(gl.getUniformLocation(this.progYuv, 'uTexV'), 2);
    }

    _compileShader(type, src) {
      const gl = this.gl;
      const sh = gl.createShader(type);
      gl.shaderSource(sh, src);
      gl.compileShader(sh);
      if (!gl.getShaderParameter(sh, gl.COMPILE_STATUS)) {
        const log = gl.getShaderInfoLog(sh);
        gl.deleteShader(sh);
        throw new Error(`Shader compile error: ${log}`);
      }
      return sh;
    }

    _createProgram(vsSrc, fsSrc) {
      const gl = this.gl;
      const vs = this._compileShader(gl.VERTEX_SHADER, vsSrc);
      const fs = this._compileShader(gl.FRAGMENT_SHADER, fsSrc);
      const prog = gl.createProgram();
      gl.attachShader(prog, vs);
      gl.attachShader(prog, fs);
      gl.linkProgram(prog);
      gl.deleteShader(vs);
      gl.deleteShader(fs);
      if (!gl.getProgramParameter(prog, gl.LINK_STATUS)) {
        throw new Error(`Program link error: ${gl.getProgramInfoLog(prog)}`);
      }
      return prog;
    }

    _createTexture(internalFormat) {
      const gl = this.gl;
      const tex = gl.createTexture();
      gl.bindTexture(gl.TEXTURE_2D, tex);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.LINEAR);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.LINEAR);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
      gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
      gl.texImage2D(
        gl.TEXTURE_2D, 0, internalFormat, 2, 2, 0,
        internalFormat === gl.R8 ? gl.RED : gl.RGBA,
        gl.UNSIGNED_BYTE, null
      );
      return tex;
    }

    setSize(w, h) {
      if (w > 0 && h > 0 && (this.canvas.width !== w || this.canvas.height !== h || this.streamW !== w || this.streamH !== h)) {
        this.streamW = w;
        this.streamH = h;
        this.canvas.width = w;
        this.canvas.height = h;
        this.yuvAllocatedW = 0;
        this.yuvAllocatedH = 0;
        this.rgbaAllocatedW = 0;
        this.rgbaAllocatedH = 0;
        this.fitToViewport();
      }
    }

    fitToViewport() {
      const vw = window.innerWidth || 1280;
      const vh = window.innerHeight || 720;
      const aspect = this.streamW / Math.max(1, this.streamH);
      let cw = vw;
      let ch = Math.round(vw / aspect);
      if (ch > vh) {
        ch = vh;
        cw = Math.round(vh * aspect);
      }
      this.canvas.style.width = `${cw}px`;
      this.canvas.style.height = `${ch}px`;
      if (this.onViewportChanged) this.onViewportChanged();
    }

    _probeVideoFrameAsync(videoFrame, nowMs) {
      if (this.probeBusy || (nowMs - this.lastProbeMs) < 250 ||
          typeof videoFrame.copyTo !== 'function') return;
      this.lastProbeMs = nowMs;
      let clone = null;
      try {
        clone = videoFrame.clone();
        const need = clone.allocationSize();
        if (!this.probeBuf || this.probeBuf.byteLength < need) {
          this.probeBuf = new Uint8Array(need);
        }
        const dst = this.probeBuf.subarray(0, need);
        this.probeBusy = true;
        clone.copyTo(dst).then(() => {
          const h = fnvStrided(dst);
          if (h !== this.lastProbeHash) {
            this.lastProbeHash = h;
            if (this.onUniqueFrame) this.onUniqueFrame(nowMs);
          }
        }).catch(() => {}).finally(() => {
          this.probeBusy = false;
          try { clone.close(); } catch (_e) {}
        });
      } catch (_e) {
        this.probeBusy = false;
        if (clone) {
          try { clone.close(); } catch (_e2) {}
        }
      }
    }

    _checkPlaneUnique(planeBytes, nowMs) {
      const h = wasm ? wasm.checksumMemorySlice(planeBytes) : fnvStrided(planeBytes);
      if (h !== this.lastProbeHash) {
        this.lastProbeHash = h;
        if (this.onUniqueFrame) this.onUniqueFrame(nowMs);
      }
    }

    _checkDirtyRectsUnique(w, yPlane, rects, nowMs) {
      let h = 2166136261 >>> 0;
      for (let i = 0; i < rects.length; i++) {
        const r = rects[i];
        if (r.w <= 0 || r.h <= 0) continue;
        const start = r.y * w;
        const end = Math.min(yPlane.byteLength, (r.y + r.h) * w);
        if (end <= start) continue;
        const slice = yPlane.subarray(start, end);
        const sh = wasm ? wasm.checksumMemorySlice(slice) : fnvStrided(slice);
        h = Math.imul(h ^ (sh >>> 0) ^ ((r.x << 16) | r.y), 16777619) >>> 0;
      }
      if (h !== this.lastProbeHash) {
        this.lastProbeHash = h;
        if (this.onUniqueFrame) this.onUniqueFrame(nowMs);
      }
    }

    drawVideoFrame(videoFrame, nowMs, frameSig) {
      const w = videoFrame.displayWidth || videoFrame.codedWidth;
      const h = videoFrame.displayHeight || videoFrame.codedHeight;
      this.setSize(w, h);
      if (frameSig !== undefined) {
        /* Zero-readback uniqueness tracking via compressed AVCC signature
         * (avoids 3 MB VideoFrame.copyTo() GPU->CPU pipeline stalls). */
        if (frameSig !== this.lastProbeHash) {
          this.lastProbeHash = frameSig;
          if (this.onUniqueFrame) this.onUniqueFrame(nowMs);
        }
      } else {
        this._probeVideoFrameAsync(videoFrame, nowMs);
      }

      if (!this.gl) {
        this.ctx2d.drawImage(videoFrame, 0, 0, this.canvas.width, this.canvas.height);
        return;
      }

      const gl = this.gl;
      gl.activeTexture(gl.TEXTURE0);
      gl.bindTexture(gl.TEXTURE_2D, this.texRgba);
      gl.pixelStorei(gl.UNPACK_ALIGNMENT, 4);
      if (this.rgbaAllocatedW === w && this.rgbaAllocatedH === h) {
        gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, gl.RGBA, gl.UNSIGNED_BYTE, videoFrame);
      } else {
        gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, gl.RGBA, gl.UNSIGNED_BYTE, videoFrame);
        this.rgbaAllocatedW = w;
        this.rgbaAllocatedH = h;
      }

      gl.bindFramebuffer(gl.FRAMEBUFFER, null);
      gl.viewport(0, 0, this.canvas.width, this.canvas.height);
      gl.bindVertexArray(this.vao);
      gl.useProgram(this.progRgba);
      gl.drawArrays(gl.TRIANGLE_STRIP, 0, 4);
    }

    drawYuv420(w, h, yPlane, uPlane, vPlane, nowMs) {
      this.setSize(w, h);
      this._checkPlaneUnique(yPlane, nowMs);
      if (!this.gl) return;
      const gl = this.gl;
      const reuse = (this.yuvAllocatedW === w && this.yuvAllocatedH === h);
      const uvW = w >>> 1;
      const uvH = h >>> 1;

      gl.pixelStorei(gl.UNPACK_ALIGNMENT, 1);
      gl.pixelStorei(gl.UNPACK_ROW_LENGTH, 0);
      gl.pixelStorei(gl.UNPACK_SKIP_PIXELS, 0);
      gl.pixelStorei(gl.UNPACK_SKIP_ROWS, 0);

      gl.activeTexture(gl.TEXTURE0);
      gl.bindTexture(gl.TEXTURE_2D, this.texY);
      if (reuse) {
        gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, w, h, gl.RED, gl.UNSIGNED_BYTE, yPlane);
      } else {
        gl.texImage2D(gl.TEXTURE_2D, 0, gl.R8, w, h, 0, gl.RED, gl.UNSIGNED_BYTE, yPlane);
      }

      gl.activeTexture(gl.TEXTURE1);
      gl.bindTexture(gl.TEXTURE_2D, this.texU);
      if (reuse) {
        gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, uvW, uvH, gl.RED, gl.UNSIGNED_BYTE, uPlane);
      } else {
        gl.texImage2D(gl.TEXTURE_2D, 0, gl.R8, uvW, uvH, 0, gl.RED, gl.UNSIGNED_BYTE, uPlane);
      }

      gl.activeTexture(gl.TEXTURE2);
      gl.bindTexture(gl.TEXTURE_2D, this.texV);
      if (reuse) {
        gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, uvW, uvH, gl.RED, gl.UNSIGNED_BYTE, vPlane);
      } else {
        gl.texImage2D(gl.TEXTURE_2D, 0, gl.R8, uvW, uvH, 0, gl.RED, gl.UNSIGNED_BYTE, vPlane);
      }

      this.yuvAllocatedW = w;
      this.yuvAllocatedH = h;

      gl.bindFramebuffer(gl.FRAMEBUFFER, null);
      gl.viewport(0, 0, this.canvas.width, this.canvas.height);
      gl.bindVertexArray(this.vao);
      gl.useProgram(this.progYuv);
      gl.drawArrays(gl.TRIANGLE_STRIP, 0, 4);
    }

    drawYuv420Dirty(w, h, yPlane, uPlane, vPlane, rects, nowMs) {
      if (!this.gl || this.yuvAllocatedW !== w || this.yuvAllocatedH !== h ||
          !rects || rects.length === 0) {
        this.drawYuv420(w, h, yPlane, uPlane, vPlane, nowMs);
        return;
      }
      this.setSize(w, h);
      this._checkDirtyRectsUnique(w, yPlane, rects, nowMs);
      const gl = this.gl;
      const uvW = w >>> 1;

      gl.pixelStorei(gl.UNPACK_ALIGNMENT, 1);
      for (let i = 0; i < rects.length; i++) {
        const r = rects[i];
        if (r.w <= 0 || r.h <= 0) continue;

        /* Y plane sub-rect upload */
        gl.pixelStorei(gl.UNPACK_ROW_LENGTH, w);
        gl.pixelStorei(gl.UNPACK_SKIP_PIXELS, r.x);
        gl.pixelStorei(gl.UNPACK_SKIP_ROWS, r.y);
        gl.activeTexture(gl.TEXTURE0);
        gl.bindTexture(gl.TEXTURE_2D, this.texY);
        gl.texSubImage2D(gl.TEXTURE_2D, 0, r.x, r.y, r.w, r.h, gl.RED, gl.UNSIGNED_BYTE, yPlane);

        /* U & V plane sub-rect uploads */
        const ux = r.x >>> 1;
        const uy = r.y >>> 1;
        const uw = (r.w + 1) >>> 1;
        const uh = (r.h + 1) >>> 1;
        gl.pixelStorei(gl.UNPACK_ROW_LENGTH, uvW);
        gl.pixelStorei(gl.UNPACK_SKIP_PIXELS, ux);
        gl.pixelStorei(gl.UNPACK_SKIP_ROWS, uy);

        gl.activeTexture(gl.TEXTURE1);
        gl.bindTexture(gl.TEXTURE_2D, this.texU);
        gl.texSubImage2D(gl.TEXTURE_2D, 0, ux, uy, uw, uh, gl.RED, gl.UNSIGNED_BYTE, uPlane);

        gl.activeTexture(gl.TEXTURE2);
        gl.bindTexture(gl.TEXTURE_2D, this.texV);
        gl.texSubImage2D(gl.TEXTURE_2D, 0, ux, uy, uw, uh, gl.RED, gl.UNSIGNED_BYTE, vPlane);
      }

      /* Reset unpack state for subsequent full-frame uploads. */
      gl.pixelStorei(gl.UNPACK_ROW_LENGTH, 0);
      gl.pixelStorei(gl.UNPACK_SKIP_PIXELS, 0);
      gl.pixelStorei(gl.UNPACK_SKIP_ROWS, 0);

      gl.bindFramebuffer(gl.FRAMEBUFFER, null);
      gl.viewport(0, 0, this.canvas.width, this.canvas.height);
      gl.bindVertexArray(this.vao);
      gl.useProgram(this.progYuv);
      gl.drawArrays(gl.TRIANGLE_STRIP, 0, 4);
    }

    drawRgbaBytes(w, h, rgbaBytes, nowMs) {
      this.setSize(w, h);
      this._checkPlaneUnique(rgbaBytes, nowMs);
      if (!this.gl) {
        const img = new ImageData(new Uint8ClampedArray(rgbaBytes.buffer, rgbaBytes.byteOffset, w * h * 4), w, h);
        this.ctx2d.putImageData(img, 0, 0);
        return;
      }

      const gl = this.gl;
      gl.activeTexture(gl.TEXTURE0);
      gl.bindTexture(gl.TEXTURE_2D, this.texRgba);
      gl.pixelStorei(gl.UNPACK_ALIGNMENT, 4);
      if (this.rgbaAllocatedW === w && this.rgbaAllocatedH === h) {
        gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, w, h, gl.RGBA, gl.UNSIGNED_BYTE, rgbaBytes);
      } else {
        gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, w, h, 0, gl.RGBA, gl.UNSIGNED_BYTE, rgbaBytes);
        this.rgbaAllocatedW = w;
        this.rgbaAllocatedH = h;
      }

      gl.bindFramebuffer(gl.FRAMEBUFFER, null);
      gl.viewport(0, 0, this.canvas.width, this.canvas.height);
      gl.bindVertexArray(this.vao);
      gl.useProgram(this.progRgba);
      gl.drawArrays(gl.TRIANGLE_STRIP, 0, 4);
    }
  }

  /* ---- Application State ---- */
  let wasm = null;
  let renderer = null;
  let audioPlayer = null;
  let ws = null;
  let reconnectTimer = null;
  let pingTimer = null;
  let hudTimer = null;
  let currentUsername = '';

  let enginePref = 'auto'; /* 'auto' | 'webcodecs' | 'wasm-simd' */
  let codecPref = CODEC_AUTO; /* 0=auto, 1=h264, 2=mjpeg */
  let webcodecsBroken = false;
  let webcodecsErrCount = 0;
  let videoDecoder = null;
  let decoderConfigured = false;
  let decoderCodecStr = '';
  let decoderW = 0;
  let decoderH = 0;
  let waitingForKeyframe = true;
  let frameCounter = 0;
  const frameMetaByTs = new Map();
  const renderedTimes = [];
  const uniqueTimes = [];

  const pressedKeys = new Set();
  const pressedMouseBtns = new Set();
  let lastButtonsMask = 0;
  let skipNextRelMove = false;

  /* Reusable small C2S scratch buffers (WebSocket.send copies synchronously). */
  const pingBuf = new ArrayBuffer(9);
  const pingDv = new DataView(pingBuf);
  const keyBuf = new ArrayBuffer(5);
  const keyDv = new DataView(keyBuf);
  const mouseAbsBuf = new ArrayBuffer(7);
  const mouseAbsDv = new DataView(mouseAbsBuf);
  const mouseRelBuf = new ArrayBuffer(7);
  const mouseRelDv = new DataView(mouseRelBuf);
  const mouseBtnBuf = new ArrayBuffer(5);
  const mouseBtnDv = new DataView(mouseBtnBuf);

  /* Cached canvas bounding rect (avoids forced layout on every mousemove). */
  let cachedCanvasRect = null;
  function invalidateCanvasRect() {
    cachedCanvasRect = null;
  }
  function getCanvasRect() {
    if (!cachedCanvasRect || cachedCanvasRect.width <= 0 || cachedCanvasRect.height <= 0) {
      cachedCanvasRect = el.canvas.getBoundingClientRect();
    }
    return cachedCanvasRect;
  }

  /* Leading-edge + 8ms trailing-flush mousemove coalescing. */
  let lastMouseSendMs = 0;
  let mouseFlushTimer = null;
  let pendingAbsMove = null;
  let pendingRelDx = 0;
  let pendingRelDy = 0;
  let pendingRelMask = 0;
  let hasPendingRelMove = false;

  /* Macrotask-coalesced MJPEG decode queue (zero vsync latency on steady stream,
   * drops superseded full frames & batches partial uploads under bursts). */
  const mjpegQueue = [];
  let mjpegDrainScheduled = false;
  let mjpegChannel = null;
  function clearMjpegQueue() {
    mjpegQueue.length = 0;
  }

  /* ---- Helpers ---- */
  function showScreen(name) {
    el.screenLoading.classList.toggle('hidden', name !== 'loading');
    el.screenSetup.classList.toggle('hidden', name !== 'setup');
    el.screenLogin.classList.toggle('hidden', name !== 'login');
    el.screenDesktop.classList.toggle('hidden', name !== 'desktop');
  }

  function setAuthError(targetEl, msg) {
    if (!msg) {
      targetEl.classList.add('hidden');
      targetEl.textContent = '';
    } else {
      targetEl.textContent = msg;
      targetEl.classList.remove('hidden');
    }
  }

  function hasWebCodecsSupport() {
    return Boolean(!webcodecsBroken && window.isSecureContext && typeof window.VideoDecoder === 'function');
  }

  function activeEngineName(codecId) {
    if (codecId === CODEC_MJPEG) return 'WASM-SIMD';
    if (enginePref === 'wasm-simd') return 'WASM-SIMD';
    if (enginePref === 'webcodecs') return hasWebCodecsSupport() ? 'WebCodecs' : 'WASM-SIMD';
    return hasWebCodecsSupport() ? 'WebCodecs' : 'WASM-SIMD';
  }

  function updateHudState(statusText, dotClass) {
    el.hudStatus.textContent = statusText;
    el.hudDot.classList.remove('connected', 'error');
    if (dotClass) el.hudDot.classList.add(dotClass);
  }

  function pruneWindow(arr, nowMs) {
    const cutoff = nowMs - 1000;
    while (arr.length > 0 && arr[0] < cutoff) {
      arr.shift();
    }
  }

  function recordRenderedFrame(nowMs, seq) {
    metrics.framesRendered += 1;
    metrics.lastFrameSeq = seq;
    renderedTimes.push(nowMs);
    pruneWindow(renderedTimes, nowMs);
    metrics.clientFps = renderedTimes.length;
  }

  function updateHudNumbers() {
    const nowMs = performance.now();
    pruneWindow(renderedTimes, nowMs);
    pruneWindow(uniqueTimes, nowMs);
    metrics.clientFps = renderedTimes.length;
    metrics.uniqueFrameFps = uniqueTimes.length;

    if (wasm) {
      const st = wasm.computeStats(nowMs);
      if (st.avgDecodeMs > 0) metrics.decodeMs = Number(st.avgDecodeMs.toFixed(2));
      metrics.bitrateMbps = Number(st.bitrateMbps.toFixed(2));
    }

    el.hudEngine.textContent = metrics.decoderEngine;
    el.hudCodec.textContent = metrics.codec;
    el.hudFps.textContent = `${metrics.clientFps.toFixed(1)} (${metrics.uniqueFrameFps.toFixed(1)})`;
    el.hudMiniFps.textContent = `${metrics.clientFps.toFixed(0)} FPS`;
    el.hudDecode.textContent = `${metrics.decodeMs.toFixed(2)} ms`;
    el.hudRtt.textContent = metrics.rttMs > 0 ? `${metrics.rttMs.toFixed(2)} ms` : '- ms';
    el.hudBitrate.textContent = `${metrics.bitrateMbps.toFixed(2)} Mbps`;
    el.hudRes.textContent = metrics.width > 0 ? `${metrics.width}x${metrics.height}` : '-';

    if (audioPlayer) {
      const as = audioPlayer.getStats();
      Object.assign(metrics, as);
      if (el.hudAudio) {
        if (as.audioState === 'playing') {
          el.hudAudio.textContent = `${as.audioCodec.toUpperCase()} ${as.audioBufferMs.toFixed(0)}ms ${as.audioBitrateKbps.toFixed(0)}k`;
        } else if (as.audioState === 'suspended') {
          el.hudAudio.textContent = 'Click to unlock';
        } else if (as.audioState === 'muted') {
          el.hudAudio.textContent = 'Muted';
        } else {
          el.hudAudio.textContent = 'Idle';
        }
      }
      if (el.btnAudioMute) {
        const suspended = as.audioState === 'suspended' && !as.audioMuted;
        el.btnAudioMute.classList.toggle('hud-btn-warn', suspended);
        el.btnAudioMute.classList.toggle('active', !as.audioMuted && !suspended);
        el.btnAudioMute.textContent = as.audioMuted
          ? 'Audio: Muted'
          : (suspended ? 'Audio: Unlock' : 'Audio: On');
      }
    }
  }

  /* ---- WebSocket Binary TX ---- */
  function sendBinary(buf) {
    if (ws && ws.readyState === WebSocket.OPEN) {
      ws.send(buf);
      return true;
    }
    return false;
  }

  function sendAudioCtl(enable, prefCodec = 0) {
    const buf = new ArrayBuffer(4);
    const dv = new DataView(buf);
    dv.setUint8(0, OP_AUDIO_CTL);
    dv.setUint8(1, enable ? AUDIO_CTL_ENABLE : 0);
    dv.setUint8(2, prefCodec & 0xFF);
    dv.setUint8(3, 0);
    sendBinary(buf);
  }

  function sendClientHello() {
    const buf = new ArrayBuffer(6);
    const dv = new DataView(buf);
    const wantWebCodecs = hasWebCodecsSupport() && enginePref !== 'wasm-simd';
    let pref = codecPref;
    if (pref === CODEC_AUTO && enginePref === 'wasm-simd') {
      pref = CODEC_MJPEG;
    }
    const audioCaps = audioPlayer
      ? ((audioPlayer.caps.opus && !audioPlayer.opusBroken ? CAP_AUDIO_OPUS : 0) |
         (audioPlayer.caps.pcm ? CAP_AUDIO_PCM : 0))
      : 0;
    const caps = (wantWebCodecs ? CAP_WEBCODECS : 0) |
                 (wasm && wasm.simdEnabled ? CAP_WASM_SIMD : 0) |
                 audioCaps |
                 CAP_CLIPBOARD | CAP_RESIZE | CAP_DIRTY_RECTS;
    dv.setUint8(0, OP_CLIENT_HELLO);
    dv.setUint8(1, pref);
    dv.setUint8(2, 90);
    dv.setUint16(3, 25, true);
    dv.setUint8(5, caps);
    sendBinary(buf);
  }

  function sendRequestKeyframe() {
    const buf = new Uint8Array([OP_REQUEST_KEYFRAME]);
    sendBinary(buf.buffer);
  }

  function sendPing() {
    const us = BigInt(Math.round(performance.now() * 1000));
    pingDv.setUint8(0, OP_PING);
    pingDv.setBigUint64(1, us, true);
    sendBinary(pingBuf);
  }

  function sendKeyEvent(linuxCode, pressed) {
    keyDv.setUint8(0, OP_KEY_EVENT);
    keyDv.setUint16(1, linuxCode, true);
    keyDv.setUint8(3, pressed ? 1 : 0);
    keyDv.setUint8(4, 0);
    if (sendBinary(keyBuf)) metrics.inputEventsSent += 1;
  }

  function sendMouseAbs(xNorm, yNorm, buttonsMask, wheel) {
    mouseAbsDv.setUint8(0, OP_MOUSE_ABS);
    mouseAbsDv.setUint16(1, xNorm, true);
    mouseAbsDv.setUint16(3, yNorm, true);
    mouseAbsDv.setUint8(5, buttonsMask & 0xFF);
    mouseAbsDv.setInt8(6, Math.max(-127, Math.min(127, wheel | 0)));
    if (sendBinary(mouseAbsBuf)) metrics.inputEventsSent += 1;
  }

  function sendMouseRel(dx, dy, buttonsMask, wheel) {
    mouseRelDv.setUint8(0, OP_MOUSE_REL);
    mouseRelDv.setInt16(1, Math.max(-32768, Math.min(32767, dx | 0)), true);
    mouseRelDv.setInt16(3, Math.max(-32768, Math.min(32767, dy | 0)), true);
    mouseRelDv.setUint8(5, buttonsMask & 0xFF);
    mouseRelDv.setInt8(6, Math.max(-127, Math.min(127, wheel | 0)));
    if (sendBinary(mouseRelBuf)) metrics.inputEventsSent += 1;
  }

  function sendMouseBtn(linuxBtnCode, pressed) {
    mouseBtnDv.setUint8(0, OP_MOUSE_BTN);
    mouseBtnDv.setUint16(1, linuxBtnCode, true);
    mouseBtnDv.setUint8(3, pressed ? 1 : 0);
    mouseBtnDv.setUint8(4, 0);
    if (sendBinary(mouseBtnBuf)) metrics.inputEventsSent += 1;
  }

  function flushPendingMouse() {
    if (mouseFlushTimer !== null) {
      clearTimeout(mouseFlushTimer);
      mouseFlushTimer = null;
    }
    if (pendingAbsMove) {
      const m = pendingAbsMove;
      pendingAbsMove = null;
      lastMouseSendMs = performance.now();
      sendMouseAbs(m.xNorm, m.yNorm, m.mask, 0);
    }
    if (hasPendingRelMove) {
      const dx = pendingRelDx;
      const dy = pendingRelDy;
      const mask = pendingRelMask;
      pendingRelDx = 0;
      pendingRelDy = 0;
      hasPendingRelMove = false;
      if (dx !== 0 || dy !== 0) {
        lastMouseSendMs = performance.now();
        sendMouseRel(dx, dy, mask, 0);
      }
    }
  }

  function releaseAllInputs() {
    flushPendingMouse();
    for (const code of pressedKeys) {
      sendKeyEvent(code, 0);
    }
    pressedKeys.clear();
    for (const btnCode of pressedMouseBtns) {
      sendMouseBtn(btnCode, 0);
    }
    pressedMouseBtns.clear();
    lastButtonsMask = 0;
  }

  /* ---- WebCodecs Decoder ---- */
  function resetVideoDecoder() {
    if (videoDecoder) {
      try {
        if (videoDecoder.state !== 'closed') videoDecoder.close();
      } catch (_e) {}
    }
    videoDecoder = null;
    decoderConfigured = false;
    decoderCodecStr = '';
    decoderW = 0;
    decoderH = 0;
    waitingForKeyframe = true;
    frameMetaByTs.clear();
  }

  function ensureVideoDecoder() {
    if (videoDecoder && videoDecoder.state !== 'closed') return videoDecoder;
    videoDecoder = new VideoDecoder({
      output(videoFrame) {
        const nowMs = performance.now();
        const ts = videoFrame.timestamp;
        const meta = frameMetaByTs.get(ts);
        frameMetaByTs.delete(ts);

        const seq = meta ? meta.seq : metrics.lastFrameSeq;
        const decMs = meta ? Math.max(0.01, nowMs - meta.startMs) : 0;
        if (wasm && meta) {
          wasm.recordStat(seq, nowMs, decMs, meta.bytes, meta.isKey ? 1 : 0);
        }

        try {
          renderer.drawVideoFrame(videoFrame, nowMs, meta ? meta.sig : undefined);
          recordRenderedFrame(nowMs, seq);
        } finally {
          videoFrame.close();
        }
      },
      error(err) {
        console.error('WebCodecs VideoDecoder error:', err);
        webcodecsErrCount += 1;
        resetVideoDecoder();
        if (webcodecsErrCount >= 2 && enginePref === 'auto') {
          webcodecsBroken = true;
          sendClientHello();
        } else {
          sendRequestKeyframe();
        }
      },
    });
    return videoDecoder;
  }

  function handleH264Frame(hdr, nowMs) {
    const engine = activeEngineName(CODEC_H264);
    metrics.codec = 'H264';
    metrics.decoderEngine = engine;
    metrics.width = hdr.width;
    metrics.height = hdr.height;

    if (engine === 'WebCodecs' && hasWebCodecsSupport()) {
      const dimsChanged = decoderConfigured && (hdr.width !== decoderW || hdr.height !== decoderH);
      if (dimsChanged) {
        resetVideoDecoder();
      }

      const info = wasm.parseH264AnnexB(hdr.payloadLen, true);
      if (!info) return;

      const isKey = info.isKeyframe || (hdr.flags & FLAG_KEYFRAME) !== 0;
      if (dimsChanged && (!info.avcConfig || !isKey)) {
        sendRequestKeyframe();
        return;
      }

      if (info.configChanged || (!decoderConfigured && info.avcConfig)) {
        const dec = ensureVideoDecoder();
        const cStr = info.codecString || 'avc1.42c01f';
        if (info.avcConfig) {
          dec.configure({
            codec: cStr,
            codedWidth: hdr.width || undefined,
            codedHeight: hdr.height || undefined,
            description: info.avcConfig,
            optimizeForLatency: true,
          });
          decoderConfigured = true;
          decoderCodecStr = cStr;
          decoderW = hdr.width;
          decoderH = hdr.height;
        }
      }

      if (!decoderConfigured) {
        waitingForKeyframe = true;
        sendRequestKeyframe();
        return;
      }

      if (waitingForKeyframe && !isKey) {
        return;
      }
      waitingForKeyframe = false;
      webcodecsErrCount = 0;

      if (!info.avccData || info.avccData.byteLength === 0) {
        return;
      }

      if (videoDecoder.decodeQueueSize >= 3) {
        /* Backpressure recovery: wait for fresh IDR rather than building latency or corrupting P-chain */
        waitingForKeyframe = true;
        sendRequestKeyframe();
        return;
      }

      frameCounter += 1;
      const tsUs = hdr.captureTsUs > 0 ? hdr.captureTsUs : frameCounter * 11111;
      if (frameMetaByTs.size > 64) frameMetaByTs.clear();
      const sig = (fnvStrided(info.avccData) ^ (info.avccData.byteLength * 2654435761)) >>> 0;
      frameMetaByTs.set(tsUs, {
        startMs: nowMs,
        seq: hdr.seq,
        bytes: hdr.payloadLen + 24,
        isKey,
        sig,
      });

      const chunk = new EncodedVideoChunk({
        type: isKey ? 'key' : 'delta',
        timestamp: tsUs,
        data: info.avccData,
      });
      videoDecoder.decode(chunk);
      return;
    }

    /* WASM-SIMD software decode path for H264 if compiled into wasm */
    if (wasm.hasSoftwareDecoder()) {
      const t0 = performance.now();
      const sw = wasm.decodeSoftware(CODEC_H264, hdr.width, hdr.height, hdr.payloadLen);
      const t1 = performance.now();
      if (sw) {
        const decMs = Math.max(0.01, t1 - t0);
        wasm.recordStat(hdr.seq, t1, decMs, hdr.payloadLen + 24, (hdr.flags & FLAG_KEYFRAME) !== 0);
        if (sw.format === 'yuv420') {
          renderer.drawYuv420(sw.width, sw.height, sw.y, sw.u, sw.v, t1);
        } else if (sw.format === 'rgba') {
          renderer.drawRgbaBytes(sw.width, sw.height, sw.rgba, t1);
        }
        recordRenderedFrame(t1, hdr.seq);
      }
    }
  }

  function scheduleMjpegDrain() {
    if (mjpegDrainScheduled) return;
    mjpegDrainScheduled = true;
    if (mjpegChannel) {
      mjpegChannel.port2.postMessage(null);
    } else {
      setTimeout(drainMjpegQueue, 0);
    }
  }

  function drainMjpegQueue() {
    mjpegDrainScheduled = false;
    if (mjpegQueue.length === 0 || !wasm || !wasm.hasSoftwareDecoder()) {
      mjpegQueue.length = 0;
      return;
    }

    const batch = mjpegQueue.splice(0, mjpegQueue.length);
    let lastSw = null;
    let lastW = 0;
    let lastH = 0;
    let needFullUpload = false;
    let mergedRects = null;
    let lastSeq = 0;
    let lastT1 = 0;

    for (let i = 0; i < batch.length; i++) {
      const pktLen = wasm.copyPacket(batch[i]);
      const hdr = wasm.parseHeader(pktLen);
      if (!hdr || hdr.type !== MSG_VIDEO_FRAME || hdr.codec !== CODEC_MJPEG) continue;

      metrics.codec = 'MJPEG';
      metrics.decoderEngine = 'WASM-SIMD';
      metrics.width = hdr.width;
      metrics.height = hdr.height;
      if ((hdr.flags & FLAG_ZERO_COPY) !== 0) metrics.zeroCopyFrames += 1;

      const isPartial = (hdr.flags & FLAG_PARTIAL) !== 0;
      const t0 = performance.now();
      const sw = (isPartial && typeof wasm.decodeSoftwarePartial === 'function')
        ? wasm.decodeSoftwarePartial(CODEC_MJPEG, hdr.width, hdr.height, hdr.payloadLen)
        : wasm.decodeSoftware(CODEC_MJPEG, hdr.width, hdr.height, hdr.payloadLen);
      const t1 = performance.now();
      if (!sw) {
        if (isPartial) sendRequestKeyframe();
        continue;
      }

      const decMs = Math.max(0.01, t1 - t0);
      wasm.recordStat(hdr.seq, t1, decMs, hdr.payloadLen + 24, isPartial ? 0 : 1);

      if (lastW !== 0 && (sw.width !== lastW || sw.height !== lastH)) {
        needFullUpload = true;
        mergedRects = null;
      }
      lastW = sw.width;
      lastH = sw.height;
      lastSw = sw;
      lastSeq = hdr.seq;
      lastT1 = t1;

      if (isPartial && sw.rects) {
        metrics.partialFrames += 1;
        if (!needFullUpload) {
          if (!mergedRects) {
            mergedRects = sw.rects;
          } else {
            mergedRects = mergedRects.concat(sw.rects);
          }
        }
      } else {
        needFullUpload = true;
        mergedRects = null;
      }
    }

    if (!lastSw) return;
    if (lastSw.format === 'yuv420') {
      if (!needFullUpload && mergedRects && mergedRects.length > 0) {
        renderer.drawYuv420Dirty(lastSw.width, lastSw.height, lastSw.y, lastSw.u, lastSw.v, mergedRects, lastT1);
      } else {
        renderer.drawYuv420(lastSw.width, lastSw.height, lastSw.y, lastSw.u, lastSw.v, lastT1);
      }
    } else if (lastSw.format === 'rgba') {
      renderer.drawRgbaBytes(lastSw.width, lastSw.height, lastSw.rgba, lastT1);
    }
    recordRenderedFrame(lastT1, lastSeq);
  }

  function enqueueMjpegPacket(arrayBuffer, flags) {
    const isPartial = (flags & FLAG_PARTIAL) !== 0;
    if (!isPartial) {
      /* A full MJPEG frame supersedes any older queued full or partial frames. */
      mjpegQueue.length = 0;
    } else if (mjpegQueue.length >= 16) {
      /* Severe main-thread stall: drop stale partial backlog and request clean refresh. */
      mjpegQueue.length = 0;
      sendRequestKeyframe();
      return;
    }
    mjpegQueue.push(arrayBuffer);
    scheduleMjpegDrain();
  }

  function handleWsBinary(arrayBuffer) {
    /* Fast-path MJPEG video frames into macrotask-coalesced queue before copying
     * into WASM memory so bursts never decode superseded full frames. */
    if (arrayBuffer.byteLength >= 24) {
      const peek = new Uint8Array(arrayBuffer, 0, 3);
      if (peek[0] === MSG_VIDEO_FRAME && peek[1] === CODEC_MJPEG) {
        enqueueMjpegPacket(arrayBuffer, peek[2]);
        return;
      }
    }

    const nowMs = performance.now();
    const pktLen = wasm.copyPacket(arrayBuffer);
    const hdr = wasm.parseHeader(pktLen);
    if (!hdr) return;

    if (hdr.type === MSG_VIDEO_FRAME) {
      if (hdr.codec === CODEC_H264) {
        if ((hdr.flags & FLAG_ZERO_COPY) !== 0) metrics.zeroCopyFrames += 1;
        handleH264Frame(hdr, nowMs);
      }
      return;
    }

    if (hdr.type === MSG_AUDIO_FRAME) {
      if (audioPlayer) {
        audioPlayer.handlePacket(hdr, wasm.getPayloadSlice(hdr.payloadLen));
      }
      return;
    }

    const payload = wasm.getPayloadSlice(hdr.payloadLen);
    const dv = new DataView(payload.buffer, payload.byteOffset, payload.byteLength);

    if (hdr.type === MSG_HELLO_ACK && payload.byteLength >= 8) {
      const negCodec = dv.getUint8(0);
      metrics.codec = negCodec === CODEC_MJPEG ? 'MJPEG' : 'H264';
      metrics.decoderEngine = activeEngineName(negCodec);
      metrics.serverCaps = dv.getUint32(4, true);
      if (window.__hbrdpQolHooks && window.__hbrdpQolHooks.onHelloAck) {
        window.__hbrdpQolHooks.onHelloAck(hdr, metrics.serverCaps);
      }
      sendRequestKeyframe();
    } else if (hdr.type === MSG_PONG && payload.byteLength >= 8) {
      const sentUs = Number(dv.getBigUint64(0, true));
      const nowUs = performance.now() * 1000;
      const rtt = Math.max(0, (nowUs - sentUs) / 1000);
      metrics.rttMs = Number(rtt.toFixed(2));
    } else if (hdr.type === MSG_STATS && payload.byteLength >= 32) {
      metrics.serverFps = Number(dv.getFloat32(0, true).toFixed(1));
      metrics.encodeMs = Number(dv.getFloat32(4, true).toFixed(2));
      metrics.droppedFrames = dv.getUint32(28, true);
    } else if (hdr.type === MSG_CLIPBOARD) {
      if (window.__hbrdpQolHooks && window.__hbrdpQolHooks.onClipboard) {
        window.__hbrdpQolHooks.onClipboard(hdr, payload);
      }
    } else if (hdr.type === MSG_DISPLAY_RESIZE) {
      if (payload.byteLength >= 3) {
        const status = dv.getUint8(2);
        if ((status === 0 || status === 1) && renderer) {
          renderer.yuvAllocatedW = 0;
          renderer.yuvAllocatedH = 0;
          renderer.rgbaAllocatedW = 0;
          renderer.rgbaAllocatedH = 0;
          clearMjpegQueue();
          invalidateCanvasRect();
        }
      }
      if (window.__hbrdpQolHooks && window.__hbrdpQolHooks.onDisplayResize) {
        window.__hbrdpQolHooks.onDisplayResize(hdr, payload);
      }
    }
  }

  /* ---- WebSocket Lifecycle ---- */
  function disconnectWs() {
    if (reconnectTimer) {
      clearTimeout(reconnectTimer);
      reconnectTimer = null;
    }
    if (pingTimer) {
      clearInterval(pingTimer);
      pingTimer = null;
    }
    releaseAllInputs();
    clearMjpegQueue();
    resetVideoDecoder();
    if (audioPlayer) audioPlayer.reset();
    if (ws) {
      try {
        ws.onclose = null;
        ws.onerror = null;
        ws.onmessage = null;
        ws.close();
      } catch (_e) {}
      ws = null;
    }
    metrics.wsConnected = false;
  }

  function connectWs() {
    disconnectWs();
    if (metrics.authState !== 'authenticated') return;

    const proto = window.location.protocol === 'https:' ? 'wss:' : 'ws:';
    const wsUrl = `${proto}//${window.location.host}/ws`;
    updateHudState('Connecting', '');

    ws = new WebSocket(wsUrl);
    ws.binaryType = 'arraybuffer';

    ws.onopen = () => {
      metrics.wsConnected = true;
      updateHudState('Connected', 'connected');
      if (wasm) {
        wasm.resetH264();
        wasm.resetStats();
      }
      sendClientHello();
      if (audioPlayer && (audioPlayer.muted || audioPlayer.prefCodec !== 0)) {
        sendAudioCtl(!audioPlayer.muted, audioPlayer.prefCodec);
      }
      sendPing();
      pingTimer = setInterval(sendPing, 1000);
      if (window.__hbrdpQolHooks && window.__hbrdpQolHooks.onWsState) {
        window.__hbrdpQolHooks.onWsState(true);
      }
      el.canvas.focus({ preventScroll: true });
    };

    ws.onmessage = (ev) => {
      if (ev.data instanceof ArrayBuffer) {
        handleWsBinary(ev.data);
      }
    };

    ws.onerror = () => {
      updateHudState('Error', 'error');
    };

    ws.onclose = (ev) => {
      metrics.wsConnected = false;
      if (window.__hbrdpQolHooks && window.__hbrdpQolHooks.onWsState) {
        window.__hbrdpQolHooks.onWsState(false);
      }
      releaseAllInputs();
      resetVideoDecoder();
      if (pingTimer) {
        clearInterval(pingTimer);
        pingTimer = null;
      }
      if (ev.code === 1008 || ev.code === 4401) {
        checkAuthStatus();
        return;
      }
      if (metrics.authState === 'authenticated') {
        updateHudState('Reconnecting', 'error');
        reconnectTimer = setTimeout(connectWs, 1000);
      }
    };
  }

  /* ---- Auth Flow ---- */
  async function apiJson(url, opts = {}) {
    const resp = await fetch(url, {
      credentials: 'same-origin',
      headers: { 'Content-Type': 'application/json', ...(opts.headers || {}) },
      ...opts,
    });
    let data = null;
    try {
      data = await resp.json();
    } catch (_e) {}
    return { status: resp.status, ok: resp.ok, data };
  }

  async function enterAuthenticated(username) {
    currentUsername = username || '';
    metrics.authState = 'authenticated';
    showScreen('desktop');
    renderer.fitToViewport();
    el.canvas.focus({ preventScroll: true });
    connectWs();
  }

  async function checkAuthStatus() {
    disconnectWs();
    try {
      const res = await apiJson('/api/auth/status', { method: 'GET' });
      if (!res.ok || !res.data) {
        metrics.authState = 'loading';
        showScreen('loading');
        setAuthError(el.loadingError, `Server returned HTTP ${res.status}`);
        return;
      }
      const { initialized, authenticated, username } = res.data;
      if (!initialized) {
        metrics.authState = 'setup';
        setAuthError(el.setupError, '');
        showScreen('setup');
        el.setupUsername.focus();
      } else if (!authenticated) {
        metrics.authState = 'login';
        setAuthError(el.loginError, '');
        showScreen('login');
        el.loginUsername.focus();
      } else {
        await enterAuthenticated(username);
      }
    } catch (err) {
      metrics.authState = 'loading';
      showScreen('loading');
      setAuthError(el.loadingError, `Failed to reach server: ${err.message}`);
    }
  }

  el.setupForm.addEventListener('submit', async (e) => {
    e.preventDefault();
    const username = el.setupUsername.value.trim();
    const password = el.setupPassword.value;
    const confirm = el.setupConfirm.value;
    setAuthError(el.setupError, '');

    if (!username) {
      setAuthError(el.setupError, 'Username is required.');
      return;
    }
    if (!password) {
      setAuthError(el.setupError, 'Password is required.');
      return;
    }
    if (password !== confirm) {
      setAuthError(el.setupError, 'Passwords do not match.');
      return;
    }

    el.setupSubmit.disabled = true;
    try {
      const res = await apiJson('/api/auth/setup', {
        method: 'POST',
        body: JSON.stringify({ username, password }),
      });
      if (res.ok) {
        el.setupPassword.value = '';
        el.setupConfirm.value = '';
        await enterAuthenticated(username);
      } else if (res.status === 409) {
        await checkAuthStatus();
      } else {
        setAuthError(el.setupError, (res.data && res.data.error) || `Setup failed (${res.status})`);
      }
    } catch (err) {
      setAuthError(el.setupError, `Network error: ${err.message}`);
    } finally {
      el.setupSubmit.disabled = false;
    }
  });

  el.loginForm.addEventListener('submit', async (e) => {
    e.preventDefault();
    const username = el.loginUsername.value.trim();
    const password = el.loginPassword.value;
    setAuthError(el.loginError, '');

    if (!username || !password) {
      setAuthError(el.loginError, 'Username and password are required.');
      return;
    }

    el.loginSubmit.disabled = true;
    try {
      const res = await apiJson('/api/auth/login', {
        method: 'POST',
        body: JSON.stringify({ username, password }),
      });
      if (res.ok) {
        el.loginPassword.value = '';
        await enterAuthenticated(username);
      } else {
        setAuthError(el.loginError, (res.data && res.data.error) || 'Invalid username or password.');
      }
    } catch (err) {
      setAuthError(el.loginError, `Network error: ${err.message}`);
    } finally {
      el.loginSubmit.disabled = false;
    }
  });

  el.btnLogout.addEventListener('click', async () => {
    disconnectWs();
    try {
      await apiJson('/api/auth/logout', { method: 'POST', body: '{}' });
    } catch (_e) {}
    if (document.pointerLockElement) document.exitPointerLock();
    if (document.fullscreenElement) document.exitFullscreen().catch(() => {});
    await checkAuthStatus();
  });

  /* ---- HUD Controls ---- */
  function returnFocusToCanvas(btn) {
    if (btn && btn.blur) btn.blur();
    el.canvas.focus({ preventScroll: true });
  }

  el.hudToggle.addEventListener('click', (e) => {
    el.hud.classList.toggle('collapsed');
    returnFocusToCanvas(e.currentTarget);
  });

  el.btnPointerLock.addEventListener('click', (e) => {
    if (document.pointerLockElement === el.canvas) {
      document.exitPointerLock();
    } else if (el.canvas.requestPointerLock) {
      const promise = el.canvas.requestPointerLock({ unadjustedMovement: true });
      if (promise && typeof promise.catch === 'function') {
        promise.catch(() => el.canvas.requestPointerLock());
      }
    }
    returnFocusToCanvas(e.currentTarget);
  });

  document.addEventListener('pointerlockchange', () => {
    const locked = document.pointerLockElement === el.canvas;
    el.btnPointerLock.classList.toggle('active', locked);
    el.btnPointerLock.textContent = locked ? 'Unlock Mouse' : 'Pointer Lock';
    if (locked) {
      skipNextRelMove = true;
    } else {
      releaseAllInputs();
    }
  });

  el.btnFullscreen.addEventListener('click', (e) => {
    if (!document.fullscreenElement) {
      el.screenDesktop.requestFullscreen().catch(() => {});
    } else {
      document.exitFullscreen().catch(() => {});
    }
    returnFocusToCanvas(e.currentTarget);
  });

  document.addEventListener('fullscreenchange', () => {
    const fs = Boolean(document.fullscreenElement);
    el.btnFullscreen.classList.toggle('active', fs);
    if (navigator.keyboard && typeof navigator.keyboard.lock === 'function') {
      if (fs) {
        navigator.keyboard.lock(['Escape', 'Tab']).catch(() => {});
      } else if (typeof navigator.keyboard.unlock === 'function') {
        navigator.keyboard.unlock();
      }
    }
    renderer.fitToViewport();
  });

  el.btnCodecToggle.addEventListener('click', (e) => {
    if (codecPref === CODEC_AUTO) {
      codecPref = CODEC_H264;
      el.btnCodecToggle.textContent = 'Codec: H264';
    } else if (codecPref === CODEC_H264) {
      codecPref = CODEC_MJPEG;
      el.btnCodecToggle.textContent = 'Codec: MJPEG';
    } else {
      codecPref = CODEC_AUTO;
      el.btnCodecToggle.textContent = 'Codec: Auto';
    }
    clearMjpegQueue();
    resetVideoDecoder();
    sendClientHello();
    sendRequestKeyframe();
    returnFocusToCanvas(e.currentTarget);
  });

  el.btnEngineToggle.addEventListener('click', (e) => {
    if (enginePref === 'auto') {
      enginePref = 'webcodecs';
      el.btnEngineToggle.textContent = 'Engine: WebCodecs';
    } else if (enginePref === 'webcodecs') {
      enginePref = 'wasm-simd';
      el.btnEngineToggle.textContent = 'Engine: WASM-SIMD';
    } else {
      enginePref = 'auto';
      el.btnEngineToggle.textContent = 'Engine: Auto';
    }
    clearMjpegQueue();
    resetVideoDecoder();
    sendClientHello();
    sendRequestKeyframe();
    returnFocusToCanvas(e.currentTarget);
  });

  el.btnKeyframe.addEventListener('click', (e) => {
    sendRequestKeyframe();
    returnFocusToCanvas(e.currentTarget);
  });

  if (el.btnAudioMute) {
    el.btnAudioMute.addEventListener('click', (e) => {
      if (audioPlayer) {
        if (!audioPlayer.muted && audioPlayer.getAudioState() === 'suspended') {
          audioPlayer.unlock();
        } else {
          audioPlayer.setMuted(!audioPlayer.muted);
        }
      }
      returnFocusToCanvas(e.currentTarget);
    });
  }

  if (el.audioVolume) {
    el.audioVolume.addEventListener('input', (e) => {
      if (!audioPlayer) return;
      const v = Number(e.target.value) / 100;
      audioPlayer.setVolume(v);
      if (v > 0 && audioPlayer.muted) {
        audioPlayer.setMuted(false);
      }
    });
    el.audioVolume.addEventListener('change', (e) => {
      returnFocusToCanvas(e.currentTarget);
    });
  }

  /* ---- Input Passthrough (Keyboard + Abs/Rel Mouse) ---- */
  function isInputActive() {
    return (
      metrics.authState === 'authenticated' &&
      ws &&
      ws.readyState === WebSocket.OPEN &&
      (document.activeElement === el.canvas || document.pointerLockElement === el.canvas)
    );
  }

  window.addEventListener('keydown', (e) => {
    if (e.ctrlKey && e.altKey && e.code === 'KeyH') {
      e.preventDefault();
      el.hud.classList.toggle('collapsed');
      return;
    }
    if (e.ctrlKey && e.altKey && e.code === 'KeyC') {
      e.preventDefault();
      if (window.__hbrdpQol && window.__hbrdpQol.openClipboardDrawer) {
        window.__hbrdpQol.openClipboardDrawer();
      }
      return;
    }
    if (!isInputActive()) return;
    const linuxCode = CODE_TO_EVDEV[e.code];
    if (linuxCode === undefined) return;
    e.preventDefault();
    e.stopPropagation();
    if (!pressedKeys.has(linuxCode)) {
      flushPendingMouse();
      pressedKeys.add(linuxCode);
      sendKeyEvent(linuxCode, 1);
    }
  }, true);

  window.addEventListener('keyup', (e) => {
    if (!isInputActive() && pressedKeys.size === 0) return;
    const linuxCode = CODE_TO_EVDEV[e.code];
    if (linuxCode === undefined) return;
    if (isInputActive()) {
      e.preventDefault();
      e.stopPropagation();
    }
    if (pressedKeys.has(linuxCode)) {
      flushPendingMouse();
      pressedKeys.delete(linuxCode);
      sendKeyEvent(linuxCode, 0);
    }
  }, true);

  function computeAbsCoords(clientX, clientY) {
    const rect = getCanvasRect();
    const rx = (clientX - rect.left) / Math.max(1, rect.width);
    const ry = (clientY - rect.top) / Math.max(1, rect.height);
    const xNorm = Math.max(0, Math.min(ABS_MAX, Math.round(rx * ABS_MAX)));
    const yNorm = Math.max(0, Math.min(ABS_MAX, Math.round(ry * ABS_MAX)));
    return { xNorm, yNorm };
  }

  function scheduleMouseFlush(nowMs) {
    if (mouseFlushTimer !== null) return;
    const delay = Math.max(1, Math.ceil(8 - (nowMs - lastMouseSendMs)));
    mouseFlushTimer = setTimeout(flushPendingMouse, delay);
  }

  el.canvas.addEventListener('mousemove', (e) => {
    if (metrics.authState !== 'authenticated' || !ws || ws.readyState !== WebSocket.OPEN) return;
    const mask = e.buttons & 0x1F;
    const maskChanged = (mask !== lastButtonsMask);
    lastButtonsMask = mask;
    const nowMs = performance.now();

    if (document.pointerLockElement === el.canvas) {
      const dx = e.movementX || 0;
      const dy = e.movementY || 0;
      if (skipNextRelMove) {
        skipNextRelMove = false;
        if (Math.abs(dx) > 400 || Math.abs(dy) > 400) return;
      }
      if (dx === 0 && dy === 0 && !maskChanged) return;
      if (maskChanged || (!hasPendingRelMove && (nowMs - lastMouseSendMs) >= 8)) {
        flushPendingMouse();
        lastMouseSendMs = nowMs;
        sendMouseRel(dx, dy, mask, 0);
      } else {
        pendingRelDx += dx;
        pendingRelDy += dy;
        pendingRelMask = mask;
        hasPendingRelMove = true;
        scheduleMouseFlush(nowMs);
      }
    } else {
      const { xNorm, yNorm } = computeAbsCoords(e.clientX, e.clientY);
      if (maskChanged || (!pendingAbsMove && (nowMs - lastMouseSendMs) >= 8)) {
        flushPendingMouse();
        lastMouseSendMs = nowMs;
        sendMouseAbs(xNorm, yNorm, mask, 0);
      } else {
        pendingAbsMove = { xNorm, yNorm, mask };
        scheduleMouseFlush(nowMs);
      }
    }
  });

  el.canvas.addEventListener('mousedown', (e) => {
    if (metrics.authState !== 'authenticated') return;
    el.canvas.focus({ preventScroll: true });
    if (!ws || ws.readyState !== WebSocket.OPEN) return;
    e.preventDefault();
    if (document.pointerLockElement !== el.canvas) {
      /* Discard stale queued abs move; send exact click coordinates before MOUSE_BTN. */
      pendingAbsMove = null;
      if (mouseFlushTimer !== null) {
        clearTimeout(mouseFlushTimer);
        mouseFlushTimer = null;
      }
      const { xNorm, yNorm } = computeAbsCoords(e.clientX, e.clientY);
      lastMouseSendMs = performance.now();
      sendMouseAbs(xNorm, yNorm, lastButtonsMask, 0);
    } else {
      flushPendingMouse();
    }
    lastButtonsMask = e.buttons & 0x1F;
    const btnCode = mouseButtonToEvdev(e.button);
    if (btnCode !== 0) {
      pressedMouseBtns.add(btnCode);
      sendMouseBtn(btnCode, 1);
    }
  });

  window.addEventListener('mouseup', (e) => {
    if (metrics.authState !== 'authenticated' || !ws || ws.readyState !== WebSocket.OPEN) return;
    const btnCode = mouseButtonToEvdev(e.button);
    if (btnCode !== 0 && pressedMouseBtns.has(btnCode)) {
      flushPendingMouse();
      pressedMouseBtns.delete(btnCode);
      lastButtonsMask = e.buttons & 0x1F;
      sendMouseBtn(btnCode, 0);
    }
  });

  el.canvas.addEventListener('wheel', (e) => {
    if (metrics.authState !== 'authenticated' || !ws || ws.readyState !== WebSocket.OPEN) return;
    e.preventDefault();
    const wheel = e.deltaY < 0 ? 1 : (e.deltaY > 0 ? -1 : 0);
    if (wheel === 0) return;
    flushPendingMouse();
    if (document.pointerLockElement === el.canvas) {
      sendMouseRel(0, 0, lastButtonsMask, wheel);
    } else {
      const { xNorm, yNorm } = computeAbsCoords(e.clientX, e.clientY);
      sendMouseAbs(xNorm, yNorm, lastButtonsMask, wheel);
    }
  }, { passive: false });

  el.canvas.addEventListener('contextmenu', (e) => {
    e.preventDefault();
  });

  window.addEventListener('blur', releaseAllInputs);
  document.addEventListener('visibilitychange', () => {
    if (document.hidden) releaseAllInputs();
  });
  window.addEventListener('resize', () => {
    invalidateCanvasRect();
    if (renderer) renderer.fitToViewport();
  });
  window.addEventListener('scroll', invalidateCanvasRect, { passive: true });

  /* ---- Bootstrap ---- */
  async function init() {
    if (typeof MessageChannel === 'function') {
      mjpegChannel = new MessageChannel();
      mjpegChannel.port1.onmessage = drainMjpegQueue;
    }

    renderer = new DesktopRenderer(el.canvas);
    renderer.onViewportChanged = invalidateCanvasRect;
    renderer.onUniqueFrame = (tsMs) => {
      uniqueTimes.push(tsMs);
      pruneWindow(uniqueTimes, tsMs);
      metrics.uniqueFrameFps = uniqueTimes.length;
    };
    if (typeof ResizeObserver === 'function') {
      new ResizeObserver(invalidateCanvasRect).observe(el.canvas);
    }

    try {
      wasm = await window.HbrdpWasm.load('decoder.wasm');
    } catch (err) {
      showScreen('loading');
      setAuthError(el.loadingError, `Failed to load WASM SIMD decoder: ${err.message}`);
      return;
    }

    if (typeof window.HbrdpAudioPlayer === 'function') {
      audioPlayer = new window.HbrdpAudioPlayer({
        onAudioCtl: (enable, prefCodec) => sendAudioCtl(enable, prefCodec),
      });
      window.__hbrdpAudio = audioPlayer;
      await audioPlayer.detectCapabilities();
    }

    hudTimer = setInterval(updateHudNumbers, 250);
    await checkAuthStatus();
  }

  window.__hbrdpApp = {
    sendBinary,
    sendRequestKeyframe,
    returnFocusToCanvas,
    metrics,
    el,
    isConnected: () => Boolean(ws && ws.readyState === WebSocket.OPEN),
  };

  init();
})();
