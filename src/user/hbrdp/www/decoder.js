(function (global) {
  'use strict';

  const MAX_PKT_BYTES = 4 * 1024 * 1024;
  const MAX_AVCC_BYTES = 4 * 1024 * 1024;

  class HbrdpWasmDecoder {
    constructor(instance) {
      this.instance = instance;
      this.ex = instance.exports;
      this.memory = this.ex.memory;

      this.pktPtr = this.ex.hbrdp_alloc(MAX_PKT_BYTES);
      this.avccPtr = this.ex.hbrdp_alloc(MAX_AVCC_BYTES);
      this.avccCfgPtr = this.ex.hbrdp_alloc(2048);
      this.codecStrPtr = this.ex.hbrdp_alloc(32);
      this.hdrOutPtr = this.ex.hbrdp_alloc(64);
      this.h264InfoPtr = this.ex.hbrdp_alloc(64);
      this.statsOutPtr = this.ex.hbrdp_alloc(64);
      this.rectsOutPtr = this.ex.hbrdp_alloc(128);

      this.swOutPtr = 0;
      this.swOutCap = 0;
      this.simdEnabled = Boolean(this.ex.hbrdp_has_simd());
      this.version = this.ex.hbrdp_wasm_version();
    }

    _u8() {
      return new Uint8Array(this.memory.buffer);
    }

    _u32() {
      return new Uint32Array(this.memory.buffer);
    }

    _f64() {
      return new Float64Array(this.memory.buffer);
    }

    resetH264() {
      this.ex.hbrdp_h264_reset();
    }

    resetStats() {
      this.ex.hbrdp_stats_reset();
    }

    copyPacket(arrayBuffer) {
      const src = new Uint8Array(arrayBuffer);
      if (src.byteLength > MAX_PKT_BYTES) {
        throw new Error(`Packet too large: ${src.byteLength}`);
      }
      this._u8().set(src, this.pktPtr);
      return src.byteLength;
    }

    parseHeader(pktLen) {
      const rc = this.ex.hbrdp_parse_header(this.pktPtr, pktLen, this.hdrOutPtr);
      if (rc !== 0) return null;
      const u32 = this._u32();
      const base = this.hdrOutPtr >>> 2;
      const tsLo = u32[base + 7];
      const tsHi = u32[base + 8];
      return {
        type: u32[base + 0],
        codec: u32[base + 1],
        flags: u32[base + 2],
        reserved: u32[base + 3],
        seq: u32[base + 4],
        width: u32[base + 5],
        height: u32[base + 6],
        captureTsUs: tsHi * 4294967296 + tsLo,
        payloadLen: u32[base + 9],
        payloadPtr: this.pktPtr + 24,
      };
    }

    parseH264AnnexB(payloadLen, stripParamSets = true) {
      const rc = this.ex.hbrdp_h264_parse_annexb(
        this.pktPtr + 24,
        payloadLen,
        this.avccPtr,
        MAX_AVCC_BYTES,
        stripParamSets ? 1 : 0,
        this.h264InfoPtr
      );
      if (rc < 0) return null;

      const u32 = this._u32();
      const base = this.h264InfoPtr >>> 2;
      const info = {
        avccLen: u32[base + 0],
        nalCount: u32[base + 1],
        isKeyframe: u32[base + 2] !== 0,
        hasSps: u32[base + 3] !== 0,
        hasPps: u32[base + 4] !== 0,
        configChanged: u32[base + 5] !== 0,
        hasVcl: u32[base + 6] !== 0,
        profileIdc: u32[base + 7],
        profileCompat: u32[base + 8],
        levelIdc: u32[base + 9],
        avccData: null,
        avcConfig: null,
        codecString: null,
      };

      const u8 = this._u8();
      if (info.avccLen > 0) {
        info.avccData = u8.slice(this.avccPtr, this.avccPtr + info.avccLen);
      }

      if (this.ex.hbrdp_h264_has_params()) {
        const cfgLen = this.ex.hbrdp_h264_build_avcc(this.avccCfgPtr, 2048);
        if (cfgLen > 0) {
          info.avcConfig = u8.slice(this.avccCfgPtr, this.avccCfgPtr + cfgLen);
        }
        const strLen = this.ex.hbrdp_h264_get_codec_string(this.codecStrPtr, 32);
        if (strLen > 0) {
          let s = '';
          for (let i = 0; i < strLen; i++) {
            s += String.fromCharCode(u8[this.codecStrPtr + i]);
          }
          info.codecString = s;
        }
      }

      return info;
    }

    getPayloadSlice(payloadLen) {
      return this._u8().subarray(this.pktPtr + 24, this.pktPtr + 24 + payloadLen);
    }

    recordStat(seq, recvMs, decodeMs, bytes, isKeyframe) {
      this.ex.hbrdp_stats_record(seq >>> 0, recvMs, decodeMs, bytes >>> 0, isKeyframe ? 1 : 0);
    }

    computeStats(nowMs) {
      this.ex.hbrdp_stats_compute(nowMs, this.statsOutPtr);
      const f64 = this._f64();
      const u32 = this._u32();
      const fBase = this.statsOutPtr >>> 3;
      const uBase = this.statsOutPtr >>> 2;
      return {
        fps: f64[fBase + 0],
        avgDecodeMs: f64[fBase + 1],
        p95DecodeMs: f64[fBase + 2],
        bitrateMbps: f64[fBase + 3],
        count1s: u32[uBase + 8],
        keyframes1s: u32[uBase + 9],
      };
    }

    hasSoftwareDecoder() {
      return typeof this.ex.hbrdp_sw_decode === 'function';
    }

    checksumMemorySlice(subarray) {
      if (!subarray || subarray.byteLength === 0) return 0;
      return this.ex.hbrdp_simd_checksum32(subarray.byteOffset, subarray.byteLength) >>> 0;
    }

    decodeSoftware(codec, width, height, payloadLen) {
      if (!this.hasSoftwareDecoder()) return null;
      const needBytes = width * height * 4;
      if (needBytes > this.swOutCap) {
        this.swOutPtr = this.ex.hbrdp_alloc(needBytes);
        this.swOutCap = needBytes;
      }
      const fmt = this.ex.hbrdp_sw_decode(
        codec,
        width,
        height,
        this.pktPtr + 24,
        payloadLen,
        this.swOutPtr,
        this.swOutCap
      );
      if (fmt < 0) return null;
      const u8 = this._u8();
      if (fmt === 1) {
        /* Planar YUV420 (Y: w*h, U: (w/2)*(h/2), V: (w/2)*(h/2)) */
        const yLen = width * height;
        const uvLen = (width >>> 1) * (height >>> 1);
        return {
          format: 'yuv420',
          width,
          height,
          y: u8.subarray(this.swOutPtr, this.swOutPtr + yLen),
          u: u8.subarray(this.swOutPtr + yLen, this.swOutPtr + yLen + uvLen),
          v: u8.subarray(this.swOutPtr + yLen + uvLen, this.swOutPtr + yLen + uvLen * 2),
        };
      }
      if (fmt === 2) {
        /* Packed RGBA */
        return {
          format: 'rgba',
          width,
          height,
          rgba: u8.subarray(this.swOutPtr, this.swOutPtr + width * height * 4),
        };
      }
      return null;
    }

    decodeSoftwarePartial(codec, width, height, payloadLen) {
      if (typeof this.ex.hbrdp_sw_decode_partial !== 'function') return null;
      const needBytes = width * height * 4;
      if (needBytes > this.swOutCap) {
        this.swOutPtr = this.ex.hbrdp_alloc(needBytes);
        this.swOutCap = needBytes;
      }
      const nRects = this.ex.hbrdp_sw_decode_partial(
        codec,
        width,
        height,
        this.pktPtr + 24,
        payloadLen,
        this.swOutPtr,
        this.swOutCap,
        this.rectsOutPtr,
        16
      );
      if (nRects <= 0) return null;
      const u8 = this._u8();
      const u16 = new Uint16Array(this.memory.buffer);
      const rBase = this.rectsOutPtr >>> 1;
      const rects = [];
      for (let i = 0; i < nRects; i++) {
        rects.push({
          x: u16[rBase + i * 4 + 0],
          y: u16[rBase + i * 4 + 1],
          w: u16[rBase + i * 4 + 2],
          h: u16[rBase + i * 4 + 3],
        });
      }
      const yLen = width * height;
      const uvLen = (width >>> 1) * (height >>> 1);
      return {
        format: 'yuv420',
        width,
        height,
        rects,
        y: u8.subarray(this.swOutPtr, this.swOutPtr + yLen),
        u: u8.subarray(this.swOutPtr + yLen, this.swOutPtr + yLen + uvLen),
        v: u8.subarray(this.swOutPtr + yLen + uvLen, this.swOutPtr + yLen + uvLen * 2),
      };
    }
  }

  global.HbrdpWasm = {
    async load(url = 'decoder.wasm') {
      const imports = {};
      let result;
      if (typeof WebAssembly.instantiateStreaming === 'function') {
        try {
          const resp = await fetch(url);
          if (!resp.ok) throw new Error(`HTTP ${resp.status} loading ${url}`);
          const ct = resp.headers.get('content-type') || '';
          if (ct.includes('application/wasm')) {
            result = await WebAssembly.instantiateStreaming(resp, imports);
          } else {
            const bytes = await resp.arrayBuffer();
            result = await WebAssembly.instantiate(bytes, imports);
          }
        } catch (err) {
          const resp = await fetch(url);
          if (!resp.ok) throw err;
          const bytes = await resp.arrayBuffer();
          result = await WebAssembly.instantiate(bytes, imports);
        }
      } else {
        const resp = await fetch(url);
        if (!resp.ok) throw new Error(`HTTP ${resp.status} loading ${url}`);
        const bytes = await resp.arrayBuffer();
        result = await WebAssembly.instantiate(bytes, imports);
      }
      return new HbrdpWasmDecoder(result.instance);
    },
  };
})(window);
