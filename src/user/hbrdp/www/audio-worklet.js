/* src/user/hbrdp/www/audio-worklet.js — Low-latency stereo jitter buffer AudioWorkletProcessor. */
'use strict';

class HbrdpAudioProcessor extends AudioWorkletProcessor {
  constructor(options) {
    super();
    const opts = (options && options.processorOptions) || {};
    this.ringCap = 16384; /* ~341 ms @ 48 kHz (power of two) */
    this.ringMask = this.ringCap - 1;
    this.ringL = new Float32Array(this.ringCap);
    this.ringR = new Float32Array(this.ringCap);
    this.readPos = 0;
    this.writePos = 0;

    const sr = sampleRate || 48000;
    this.targetFrames = Math.max(256, Math.round(sr * ((opts.targetMs || 30) / 1000)));
    this.maxFrames = Math.max(this.targetFrames * 3, Math.round(sr * ((opts.maxMs || 120) / 1000)));

    this.playing = false;
    this.fadeInLeft = 0;
    this.fadeLen = 32;
    this.lastL = 0;
    this.lastR = 0;

    this.quanta = 0;
    this.lastRxQuantum = -1000;
    this.framesPlayed = 0;
    this.underruns = 0;
    this.overruns = 0;

    this.port.onmessage = (ev) => {
      const msg = ev.data;
      if (!msg) return;
      if (msg.type === 'reset') {
        this.readPos = 0;
        this.writePos = 0;
        this.playing = false;
        this.fadeInLeft = this.fadeLen;
        this.lastL = 0;
        this.lastR = 0;
        return;
      }
      if (msg.type === 'pcm' && msg.left && msg.right) {
        this._push(msg.left, msg.right);
      }
    };
  }

  _queued() {
    return this.writePos - this.readPos;
  }

  _push(left, right) {
    const n = left.length;
    if (n <= 0) return;
    this.lastRxQuantum = this.quanta;

    let q = this._queued();
    if (q + n > this.maxFrames) {
      /* Trim excess backlog down to targetFrames so latency never snowballs */
      const keep = Math.max(0, this.targetFrames - n);
      const drop = Math.max(0, q - keep);
      this.readPos += drop;
      this.overruns += 1;
    }

    /* If a single chunk exceeds ringCap, keep only the newest samples */
    let srcOff = 0;
    let toWrite = n;
    if (toWrite > this.ringCap - 128) {
      srcOff = toWrite - (this.ringCap - 128);
      toWrite = this.ringCap - 128;
    }

    const mask = this.ringMask;
    let wp = this.writePos;
    for (let i = 0; i < toWrite; i++) {
      const idx = wp & mask;
      this.ringL[idx] = left[srcOff + i];
      this.ringR[idx] = right[srcOff + i];
      wp += 1;
    }
    this.writePos = wp;

    if (!this.playing && this._queued() >= this.targetFrames) {
      this.playing = true;
      this.fadeInLeft = this.fadeLen;
    }
  }

  process(_inputs, outputs) {
    const out = outputs[0];
    if (!out || out.length === 0) return true;
    const outL = out[0];
    const outR = out.length > 1 ? out[1] : null;
    const n = outL.length;
    this.quanta += 1;

    if (this.playing) {
      const q = this._queued();
      if (q >= n) {
        const mask = this.ringMask;
        let rp = this.readPos;
        for (let i = 0; i < n; i++) {
          const idx = rp & mask;
          let l = this.ringL[idx];
          let r = this.ringR[idx];
          if (this.fadeInLeft > 0) {
            const g = (this.fadeLen - this.fadeInLeft + 1) / this.fadeLen;
            l *= g;
            r *= g;
            this.fadeInLeft -= 1;
          }
          outL[i] = l;
          if (outR) outR[i] = r;
          rp += 1;
        }
        this.readPos = rp;
        this.lastL = outL[n - 1];
        this.lastR = outR ? outR[n - 1] : this.lastL;
        this.framesPlayed += n;
      } else {
        /* Drain any partial frames, then smooth fade-out to zero (no click) */
        const mask = this.ringMask;
        let rp = this.readPos;
        for (let i = 0; i < q; i++) {
          const idx = rp & mask;
          outL[i] = this.ringL[idx];
          if (outR) outR[i] = this.ringR[idx];
          rp += 1;
        }
        this.readPos = rp;
        this.framesPlayed += q;
        const startL = q > 0 ? outL[q - 1] : this.lastL;
        const startR = q > 0 && outR ? outR[q - 1] : this.lastR;
        const rem = n - q;
        const fade = Math.min(rem, this.fadeLen);
        for (let i = 0; i < rem; i++) {
          const g = i < fade ? (1 - (i + 1) / fade) : 0;
          outL[q + i] = startL * g;
          if (outR) outR[q + i] = startR * g;
        }
        this.lastL = 0;
        this.lastR = 0;
        this.playing = false;
        this.fadeInLeft = this.fadeLen;
        /* Only count underrun if stream was actively receiving packets (<150 ms ago) */
        if (this.quanta - this.lastRxQuantum < 56) {
          this.underruns += 1;
        }
      }
    } else {
      outL.fill(0);
      if (outR) outR.fill(0);
    }

    if ((this.quanta & 15) === 0) {
      this.port.postMessage({
        type: 'stats',
        queuedFrames: this._queued(),
        framesPlayed: this.framesPlayed,
        underruns: this.underruns,
        overruns: this.overruns,
        playing: this.playing,
      });
    }
    return true;
  }
}

registerProcessor('hbrdp-audio-processor', HbrdpAudioProcessor);
