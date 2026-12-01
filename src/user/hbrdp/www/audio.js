/* src/user/hbrdp/www/audio.js — Web Audio API playback (WebCodecs Opus + S16LE PCM),
 * AudioWorklet jitter buffer, Chrome autoplay unlock, and AnalyserNode telemetry.
 */
(function (global) {
  'use strict';

  const ACODEC_NONE = 0;
  const ACODEC_OPUS = 1;
  const ACODEC_PCM_S16LE = 2;
  const AFLAG_DISCONT = 1 << 0;

  class HbrdpAudioPlayer {
    constructor(opts = {}) {
      this.onAudioCtl = typeof opts.onAudioCtl === 'function' ? opts.onAudioCtl : null;
      this.onStateChange = typeof opts.onStateChange === 'function' ? opts.onStateChange : null;

      this.caps = { opus: false, pcm: false };
      this.opusBroken = false;
      this.opusErrCount = 0;

      this.ctx = null;
      this.gainNode = null;
      this.analyser = null;
      this.workletNode = null;
      this.workletReady = false;
      this.workletFailed = false;
      this.preWorkletQueue = [];
      this.initializingCtx = null;

      /* Fallback AudioBufferSourceNode scheduler (non-secure HTTP on LAN) */
      this.fallbackNextTime = 0;
      this.fallbackPlayedFrames = 0;

      /* WebCodecs Opus decoder */
      this.decoder = null;
      this.decoderRate = 0;
      this.decoderChannels = 0;
      this.decoderFrameCounter = 0;

      /* Control state */
      this.muted = false;
      this.volume = 1.0;
      this.prefCodec = 0; /* 0=auto, 1=opus, 2=pcm */

      /* Telemetry */
      this.activeCodec = 'none';
      this.sampleRate = 0;
      this.channels = 0;
      this.packetsRx = 0;
      this.framesDecoded = 0;
      this.framesPlayed = 0;
      this.bufferMs = 0;
      this.underruns = 0;
      this.overruns = 0;
      this.workletPlaying = false;
      this.lastPacketMs = 0;
      this.rxBytesWindow = []; /* [{t, bytes}] */
      this.timeBuf = null;
      this.freqBuf = null;

      this._boundUnlock = () => { this.unlock(); };
      document.addEventListener('pointerdown', this._boundUnlock, true);
      document.addEventListener('keydown', this._boundUnlock, true);
      document.addEventListener('click', this._boundUnlock, true);
    }

    async detectCapabilities() {
      const AudioCtx = global.AudioContext || global.webkitAudioContext;
      const hasWebAudio = typeof AudioCtx === 'function';
      let hasOpus = false;
      if (hasWebAudio && global.isSecureContext && typeof global.AudioDecoder === 'function') {
        try {
          const sup = await global.AudioDecoder.isConfigSupported({
            codec: 'opus',
            sampleRate: 48000,
            numberOfChannels: 2,
          });
          hasOpus = Boolean(sup && sup.supported);
        } catch (_e) {
          hasOpus = false;
        }
      }
      this.caps = { opus: hasOpus, pcm: hasWebAudio };
      return this.caps;
    }

    async _ensureAudioContext() {
      if (this.ctx && (this.workletReady || this.workletFailed)) {
        return this.ctx;
      }
      if (this.initializingCtx) {
        return this.initializingCtx;
      }
      this.initializingCtx = (async () => {
        const AudioCtx = global.AudioContext || global.webkitAudioContext;
        if (typeof AudioCtx !== 'function') return null;

        if (!this.ctx) {
          this.ctx = new AudioCtx({ sampleRate: 48000, latencyHint: 'interactive' });
          this.gainNode = this.ctx.createGain();
          this.gainNode.gain.value = this.muted ? 0 : this.volume;

          this.analyser = this.ctx.createAnalyser();
          this.analyser.fftSize = 2048;
          this.analyser.smoothingTimeConstant = 0.15;
          this.timeBuf = new Float32Array(this.analyser.fftSize);
          this.freqBuf = new Float32Array(this.analyser.frequencyBinCount);

          this.gainNode.connect(this.analyser);
          this.analyser.connect(this.ctx.destination);

          this.ctx.addEventListener('statechange', () => {
            if (this.onStateChange) this.onStateChange(this.getAudioState());
          });
        }

        if (!this.workletReady && !this.workletFailed) {
          if (this.ctx.audioWorklet && typeof this.ctx.audioWorklet.addModule === 'function') {
            try {
              await this.ctx.audioWorklet.addModule('audio-worklet.js');
              this.workletNode = new AudioWorkletNode(this.ctx, 'hbrdp-audio-processor', {
                numberOfInputs: 0,
                numberOfOutputs: 1,
                outputChannelCount: [2],
                processorOptions: { targetMs: 30, maxMs: 120 },
              });
              this.workletNode.port.onmessage = (ev) => {
                const m = ev.data;
                if (!m || m.type !== 'stats') return;
                const sr = this.ctx ? this.ctx.sampleRate : 48000;
                this.bufferMs = Number(((m.queuedFrames * 1000) / Math.max(1, sr)).toFixed(1));
                this.framesPlayed = m.framesPlayed;
                this.underruns = m.underruns;
                this.overruns = m.overruns;
                this.workletPlaying = Boolean(m.playing);
              };
              this.workletNode.connect(this.gainNode);
              this.workletReady = true;
              while (this.preWorkletQueue.length > 0) {
                const item = this.preWorkletQueue.shift();
                this.workletNode.port.postMessage(
                  { type: 'pcm', left: item.left, right: item.right },
                  [item.left.buffer, item.right.buffer]
                );
              }
            } catch (err) {
              console.warn('HBRDP AudioWorklet init failed, using scheduled fallback:', err);
              this.workletFailed = true;
              this.preWorkletQueue.length = 0;
            }
          } else {
            this.workletFailed = true;
            this.preWorkletQueue.length = 0;
          }
        }
        return this.ctx;
      })();

      try {
        return await this.initializingCtx;
      } finally {
        this.initializingCtx = null;
      }
    }

    async unlock() {
      const ctx = await this._ensureAudioContext();
      if (ctx && ctx.state === 'suspended') {
        try {
          await ctx.resume();
        } catch (_e) {}
      }
      if (this.onStateChange) this.onStateChange(this.getAudioState());
    }

    reset() {
      this._closeDecoder();
      if (this.workletNode && this.workletReady) {
        try {
          this.workletNode.port.postMessage({ type: 'reset' });
        } catch (_e) {}
      }
      this.fallbackNextTime = 0;
      this.preWorkletQueue.length = 0;
      this.workletPlaying = false;
      this.bufferMs = 0;
      this.activeCodec = 'none';
      this.lastPacketMs = 0;
      this.rxBytesWindow.length = 0;
    }

    setMuted(muted) {
      this.muted = Boolean(muted);
      if (this.gainNode && this.ctx) {
        const now = this.ctx.currentTime;
        this.gainNode.gain.cancelScheduledValues(now);
        this.gainNode.gain.setTargetAtTime(this.muted ? 0.0 : this.volume, now, 0.005);
      }
      if (!this.muted) {
        this.unlock();
      } else if (this.workletNode && this.workletReady) {
        this.workletNode.port.postMessage({ type: 'reset' });
      }
      if (this.onAudioCtl) {
        this.onAudioCtl(!this.muted, this.prefCodec);
      }
      if (this.onStateChange) this.onStateChange(this.getAudioState());
    }

    setVolume(vol) {
      const v = Math.max(0, Math.min(1, Number(vol)));
      this.volume = Number.isFinite(v) ? v : 1.0;
      if (this.gainNode && this.ctx && !this.muted) {
        const now = this.ctx.currentTime;
        this.gainNode.gain.cancelScheduledValues(now);
        this.gainNode.gain.setTargetAtTime(this.volume, now, 0.005);
      }
    }

    _pushPlanarFloat32(left, right, sampleRate) {
      const n = left.length;
      if (n <= 0) return;
      this.framesDecoded += n;

      if (this.workletReady && this.workletNode) {
        this.workletNode.port.postMessage(
          { type: 'pcm', left, right },
          [left.buffer, right.buffer]
        );
        return;
      }

      if (!this.workletFailed) {
        if (this.preWorkletQueue.length < 8) {
          this.preWorkletQueue.push({ left, right });
        }
        return;
      }

      /* Non-secure HTTP fallback: AudioBufferSourceNode queue */
      if (!this.ctx || !this.gainNode) return;
      const sr = sampleRate || this.ctx.sampleRate || 48000;
      const abuf = this.ctx.createBuffer(2, n, sr);
      abuf.copyToChannel(left, 0);
      abuf.copyToChannel(right, 1);

      const src = this.ctx.createBufferSource();
      src.buffer = abuf;
      src.connect(this.gainNode);

      const now = this.ctx.currentTime;
      if (this.fallbackNextTime < now + 0.005 || this.fallbackNextTime > now + 0.15) {
        this.fallbackNextTime = now + 0.03;
      }
      src.start(this.fallbackNextTime);
      this.fallbackNextTime += n / sr;
      this.fallbackPlayedFrames += n;
      this.framesPlayed = this.fallbackPlayedFrames;
      this.bufferMs = Number((Math.max(0, this.fallbackNextTime - now) * 1000).toFixed(1));
      this.workletPlaying = this.ctx.state === 'running';
    }

    _closeDecoder() {
      if (this.decoder) {
        try {
          if (this.decoder.state !== 'closed') this.decoder.close();
        } catch (_e) {}
      }
      this.decoder = null;
      this.decoderRate = 0;
      this.decoderChannels = 0;
    }

    _handleDecodedAudioData(audioData) {
      try {
        const frames = audioData.numberOfFrames;
        const ch = audioData.numberOfChannels;
        const sr = audioData.sampleRate;
        const fmt = audioData.format;
        if (frames <= 0) return;

        let left = new Float32Array(frames);
        let right = new Float32Array(frames);

        if (fmt === 'f32-planar') {
          audioData.copyTo(left, { planeIndex: 0, format: 'f32-planar' });
          if (ch >= 2) {
            audioData.copyTo(right, { planeIndex: 1, format: 'f32-planar' });
          } else {
            right.set(left);
          }
        } else if (fmt === 'f32') {
          const inter = new Float32Array(frames * ch);
          audioData.copyTo(inter, { planeIndex: 0, format: 'f32' });
          for (let i = 0; i < frames; i++) {
            left[i] = inter[i * ch];
            right[i] = ch >= 2 ? inter[i * ch + 1] : left[i];
          }
        } else if (fmt === 's16-planar') {
          const p0 = new Int16Array(frames);
          audioData.copyTo(p0, { planeIndex: 0, format: 's16-planar' });
          for (let i = 0; i < frames; i++) left[i] = p0[i] / 32768.0;
          if (ch >= 2) {
            const p1 = new Int16Array(frames);
            audioData.copyTo(p1, { planeIndex: 1, format: 's16-planar' });
            for (let i = 0; i < frames; i++) right[i] = p1[i] / 32768.0;
          } else {
            right.set(left);
          }
        } else {
          /* Generic interleaved fallback: ask WebCodecs to convert or decode s16 */
          try {
            audioData.copyTo(left, { planeIndex: 0, format: 'f32-planar' });
            if (ch >= 2) audioData.copyTo(right, { planeIndex: 1, format: 'f32-planar' });
            else right.set(left);
          } catch (_e2) {
            const inter = new Int16Array(frames * ch);
            audioData.copyTo(inter, { planeIndex: 0, format: 's16' });
            for (let i = 0; i < frames; i++) {
              left[i] = inter[i * ch] / 32768.0;
              right[i] = (ch >= 2 ? inter[i * ch + 1] : inter[i * ch]) / 32768.0;
            }
          }
        }

        this._pushPlanarFloat32(left, right, sr);
      } finally {
        try { audioData.close(); } catch (_e) {}
      }
    }

    _ensureOpusDecoder(sampleRate, channels) {
      if (this.decoder && this.decoder.state === 'configured' &&
          this.decoderRate === sampleRate && this.decoderChannels === channels) {
        return this.decoder;
      }
      this._closeDecoder();
      this.decoder = new global.AudioDecoder({
        output: (audioData) => this._handleDecodedAudioData(audioData),
        error: (err) => {
          console.error('HBRDP WebCodecs AudioDecoder error:', err);
          this.opusErrCount += 1;
          this._closeDecoder();
          if (this.opusErrCount >= 2 && !this.opusBroken) {
            this.opusBroken = true;
            this.prefCodec = ACODEC_PCM_S16LE;
            if (this.onAudioCtl) this.onAudioCtl(!this.muted, ACODEC_PCM_S16LE);
          }
        },
      });
      this.decoder.configure({
        codec: 'opus',
        sampleRate,
        numberOfChannels: channels,
      });
      this.decoderRate = sampleRate;
      this.decoderChannels = channels;
      return this.decoder;
    }

    handlePacket(hdr, payload) {
      if (!payload || payload.byteLength < 8) return;
      const nowMs = performance.now();
      this.lastPacketMs = nowMs;
      this.packetsRx += 1;
      this.rxBytesWindow.push({ t: nowMs, bytes: payload.byteLength + 24 });

      const dv = new DataView(payload.buffer, payload.byteOffset, payload.byteLength);
      const sampleRate = dv.getUint32(0, true) || 48000;
      const frameSamples = dv.getUint16(4, true);
      const channels = dv.getUint8(6) || 2;
      const audioBytes = payload.subarray(8);

      this.sampleRate = sampleRate;
      this.channels = channels;

      if (!this.ctx && !this.initializingCtx) {
        void this._ensureAudioContext();
      }
      if (this.ctx && this.ctx.state === 'suspended') {
        /* Try resuming in case autoplay policy allows it (e.g. automated Chrome) */
        this.ctx.resume().catch(() => {});
      }

      const isDiscont = (hdr.flags & AFLAG_DISCONT) !== 0;
      if (isDiscont && this.workletNode && this.workletReady) {
        this.workletNode.port.postMessage({ type: 'reset' });
      }

      if (hdr.codec === ACODEC_OPUS) {
        this.activeCodec = 'opus';
        if (this.opusBroken || typeof global.AudioDecoder !== 'function') {
          if (this.onAudioCtl) this.onAudioCtl(!this.muted, ACODEC_PCM_S16LE);
          return;
        }
        try {
          const dec = this._ensureOpusDecoder(sampleRate, channels);
          if (dec.decodeQueueSize > 12) {
            /* Drop backlog if audio decoder fell behind */
            return;
          }
          this.decoderFrameCounter += 1;
          const tsUs = hdr.captureTsUs > 0 ? hdr.captureTsUs : this.decoderFrameCounter * 10000;
          const copy = new Uint8Array(audioBytes.byteLength);
          copy.set(audioBytes);
          const chunk = new global.EncodedAudioChunk({
            type: 'key',
            timestamp: tsUs,
            data: copy,
          });
          dec.decode(chunk);
          this.opusErrCount = 0;
        } catch (err) {
          console.error('HBRDP Opus decode exception:', err);
          this.opusErrCount += 1;
          if (this.opusErrCount >= 2) {
            this.opusBroken = true;
            this.prefCodec = ACODEC_PCM_S16LE;
            if (this.onAudioCtl) this.onAudioCtl(!this.muted, ACODEC_PCM_S16LE);
          }
        }
      } else if (hdr.codec === ACODEC_PCM_S16LE) {
        this.activeCodec = 'pcm';
        const frameBytes = channels * 2;
        const nFrames = frameSamples > 0
          ? Math.min(frameSamples, (audioBytes.byteLength / frameBytes) | 0)
          : ((audioBytes.byteLength / frameBytes) | 0);
        if (nFrames <= 0) return;

        const pcmDv = new DataView(audioBytes.buffer, audioBytes.byteOffset, audioBytes.byteLength);
        const left = new Float32Array(nFrames);
        const right = new Float32Array(nFrames);
        if (channels >= 2) {
          for (let i = 0; i < nFrames; i++) {
            left[i] = pcmDv.getInt16(i * 4, true) / 32768.0;
            right[i] = pcmDv.getInt16(i * 4 + 2, true) / 32768.0;
          }
        } else {
          for (let i = 0; i < nFrames; i++) {
            const v = pcmDv.getInt16(i * 2, true) / 32768.0;
            left[i] = v;
            right[i] = v;
          }
        }
        this._pushPlanarFloat32(left, right, sampleRate);
      }
    }

    getAudioState() {
      if (this.muted) return 'muted';
      if (this.ctx && this.ctx.state === 'suspended') return 'suspended';
      const recent = (performance.now() - this.lastPacketMs) < 500;
      if (recent && (this.workletPlaying || (this.ctx && this.ctx.state === 'running' && this.framesPlayed > 0))) {
        return 'playing';
      }
      return 'idle';
    }

    _measureAnalyser() {
      if (!this.analyser || !this.ctx || this.ctx.state !== 'running') {
        return { rmsDb: -100, peakHz: 0 };
      }
      this.analyser.getFloatTimeDomainData(this.timeBuf);
      let sumSq = 0;
      for (let i = 0; i < this.timeBuf.length; i++) {
        const s = this.timeBuf[i];
        sumSq += s * s;
      }
      const rms = Math.sqrt(sumSq / this.timeBuf.length);
      const rmsDb = rms > 1e-5 ? Number((20 * Math.log10(rms)).toFixed(1)) : -100;

      let peakHz = 0;
      if (rmsDb > -60) {
        this.analyser.getFloatFrequencyData(this.freqBuf);
        let bestBin = 1;
        let bestVal = -Infinity;
        for (let i = 1; i < this.freqBuf.length - 1; i++) {
          if (this.freqBuf[i] > bestVal) {
            bestVal = this.freqBuf[i];
            bestBin = i;
          }
        }
        /* Parabolic interpolation across (bestBin - 1, bestBin, bestBin + 1) */
        const y0 = this.freqBuf[bestBin - 1];
        const y1 = this.freqBuf[bestBin];
        const y2 = this.freqBuf[bestBin + 1];
        const denom = (y0 - 2 * y1 + y2);
        const delta = Math.abs(denom) > 1e-6 ? 0.5 * (y0 - y2) / denom : 0;
        const binHz = this.ctx.sampleRate / this.analyser.fftSize;
        peakHz = Number(((bestBin + Math.max(-0.5, Math.min(0.5, delta))) * binHz).toFixed(1));
      }
      return { rmsDb, peakHz };
    }

    getStats() {
      const now = performance.now();
      const cutoff = now - 1000;
      while (this.rxBytesWindow.length > 0 && this.rxBytesWindow[0].t < cutoff) {
        this.rxBytesWindow.shift();
      }
      let bytes1s = 0;
      for (let i = 0; i < this.rxBytesWindow.length; i++) {
        bytes1s += this.rxBytesWindow[i].bytes;
      }
      const bitrateKbps = Number(((bytes1s * 8) / 1000).toFixed(1));
      const { rmsDb, peakHz } = this._measureAnalyser();
      return {
        audioCodec: this.activeCodec,
        audioState: this.getAudioState(),
        audioSampleRate: this.sampleRate,
        audioChannels: this.channels,
        audioPacketsRx: this.packetsRx,
        audioFramesDecoded: this.framesDecoded,
        audioFramesPlayed: this.framesPlayed,
        audioBufferMs: this.bufferMs,
        audioUnderruns: this.underruns,
        audioOverruns: this.overruns,
        audioBitrateKbps: bitrateKbps,
        audioRmsDb: rmsDb,
        audioPeakHz: peakHz,
        audioMuted: this.muted,
        audioVolume: this.volume,
      };
    }
  }

  global.HbrdpAudioPlayer = HbrdpAudioPlayer;
})(window);
