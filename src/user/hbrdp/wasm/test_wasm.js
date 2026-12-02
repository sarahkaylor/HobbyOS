#!/usr/bin/env node
'use strict';

const assert = require('assert');
const fs = require('fs');
const path = require('path');

global.window = global;
require('./decoder.js');

function buildPacket(type, codec, flags, seq, w, h, tsUs, payload) {
  const pkt = new Uint8Array(24 + payload.length);
  const dv = new DataView(pkt.buffer);
  dv.setUint8(0, type);
  dv.setUint8(1, codec);
  dv.setUint8(2, flags);
  dv.setUint8(3, 0);
  dv.setUint32(4, seq, true);
  dv.setUint16(8, w, true);
  dv.setUint16(10, h, true);
  dv.setBigUint64(12, BigInt(tsUs), true);
  dv.setUint32(20, payload.length, true);
  pkt.set(payload, 24);
  return pkt;
}

(async () => {
  const wasmPath = path.join(__dirname, '..', 'www', 'decoder.wasm');
  const wasmBytes = fs.readFileSync(wasmPath);
  const mod = await WebAssembly.instantiate(wasmBytes, {});
  const ex = mod.instance.exports;

  assert.strictEqual(ex.hbrdp_wasm_version(), 0x00010000);
  assert.strictEqual(ex.hbrdp_has_simd(), 1);

  /* Test HbrdpWasmDecoder wrapper via mock fetch */
  global.fetch = async () => ({
    ok: true,
    status: 200,
    headers: { get: () => 'application/wasm' },
    arrayBuffer: async () => wasmBytes.buffer.slice(wasmBytes.byteOffset, wasmBytes.byteOffset + wasmBytes.byteLength),
  });
  const dec = await global.HbrdpWasm.load(wasmPath);
  assert.strictEqual(dec.simdEnabled, true);

  /* 1. Header parser + H.264 Annex-B -> AVCC + avcC */
  const sps = [0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0xc0, 0x1f, 0xd9, 0x00, 0xa0, 0x0b, 0x76, 0x02, 0x02, 0x02, 0x80];
  const pps = [0x00, 0x00, 0x00, 0x01, 0x68, 0xce, 0x3c, 0x80];
  const idr = [0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x21, 0xff];
  const payload1 = new Uint8Array([...sps, ...pps, ...idr]);
  const pkt1 = buildPacket(1, 1, 1, 101, 1280, 720, 987654321, payload1);

  const len1 = dec.copyPacket(pkt1.buffer);
  const hdr1 = dec.parseHeader(len1);
  assert.ok(hdr1);
  assert.strictEqual(hdr1.type, 1);
  assert.strictEqual(hdr1.codec, 1);
  assert.strictEqual(hdr1.flags, 1);
  assert.strictEqual(hdr1.seq, 101);
  assert.strictEqual(hdr1.width, 1280);
  assert.strictEqual(hdr1.height, 720);
  assert.strictEqual(hdr1.captureTsUs, 987654321);
  assert.strictEqual(hdr1.payloadLen, payload1.length);

  const h264_1 = dec.parseH264AnnexB(hdr1.payloadLen, true);
  assert.ok(h264_1);
  assert.strictEqual(h264_1.nalCount, 3);
  assert.strictEqual(h264_1.isKeyframe, true);
  assert.strictEqual(h264_1.hasSps, true);
  assert.strictEqual(h264_1.hasPps, true);
  assert.strictEqual(h264_1.configChanged, true);
  assert.strictEqual(h264_1.codecString, 'avc1.42c01f');
  assert.deepStrictEqual(Array.from(h264_1.avccData), [0, 0, 0, 5, 0x65, 0x88, 0x84, 0x21, 0xff]);
  assert.strictEqual(h264_1.avcConfig[0], 1);
  assert.strictEqual(h264_1.avcConfig[1], 0x42);

  /* Second IDR with identical SPS/PPS -> configChanged === false */
  const len2 = dec.copyPacket(pkt1.buffer);
  const hdr2 = dec.parseHeader(len2);
  const h264_2 = dec.parseH264AnnexB(hdr2.payloadLen, true);
  assert.strictEqual(h264_2.configChanged, false);

  /* Truncated packet check */
  assert.strictEqual(dec.parseHeader(10), null);

  /* 2. Stats ring */
  dec.resetStats();
  for (let i = 0; i < 10; i++) {
    dec.recordStat(i, 1000 + i * 10, 1.0 + i * 0.1, 10000, i === 0 ? 1 : 0);
  }
  const st = dec.computeStats(1100);
  assert.strictEqual(st.count1s, 10);
  assert.strictEqual(st.keyframes1s, 1);
  assert.ok(Math.abs(st.avgDecodeMs - 1.45) < 0.01);
  assert.ok(Math.abs(st.bitrateMbps - 0.8) < 0.01);

  /* 3. SIMD BGRA -> RGBA */
  const bgra = new Uint8Array([10, 20, 30, 0, 40, 50, 60, 128, 70, 80, 90, 0, 1, 2, 3, 4, 5, 6, 7, 8]);
  const srcPtr = ex.hbrdp_alloc(bgra.length);
  const dstPtr = ex.hbrdp_alloc(bgra.length);
  new Uint8Array(ex.memory.buffer).set(bgra, srcPtr);
  ex.hbrdp_simd_bgra_to_rgba(srcPtr, dstPtr, 5);
  const rgba = Array.from(new Uint8Array(ex.memory.buffer, dstPtr, 20));
  assert.deepStrictEqual(rgba, [30, 20, 10, 255, 60, 50, 40, 255, 90, 80, 70, 255, 3, 2, 1, 255, 7, 6, 5, 255]);

  /* 4. WASM SIMD MJPEG_SLICES (16x16, 2 slices: top red, bottom green) */
  const mjpegSlices = new Uint8Array([
    2, 0, 8, 0, 122, 2, 0, 0, 122, 2, 0, 0, 255, 216, 255, 224, 0, 16, 74, 70, 73, 70, 0, 1, 1, 0, 0, 1, 0, 1, 0, 0,
    255, 219, 0, 67, 0, 3, 2, 2, 3, 2, 2, 3, 3, 3, 3, 4, 3, 3, 4, 5, 8, 5, 5, 4, 4, 5, 10, 7, 7, 6, 8, 12, 10, 12, 12,
    11, 10, 11, 11, 13, 14, 18, 16, 13, 14, 17, 14, 11, 11, 16, 22, 16, 17, 19, 20, 21, 21, 21, 12, 15, 23, 24, 22, 20,
    24, 18, 20, 21, 20, 255, 219, 0, 67, 1, 3, 4, 4, 5, 4, 5, 9, 5, 5, 9, 20, 13, 11, 13, 20, 20, 20, 20, 20, 20, 20,
    20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20,
    20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 255, 192, 0, 17, 8, 0, 8, 0, 16, 3, 1, 34, 0, 2, 17, 1, 3,
    17, 1, 255, 196, 0, 31, 0, 0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11,
    255, 196, 0, 181, 16, 0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 125, 1, 2, 3, 0, 4, 17, 5, 18, 33, 49, 65, 6,
    19, 81, 97, 7, 34, 113, 20, 50, 129, 145, 161, 8, 35, 66, 177, 193, 21, 82, 209, 240, 36, 51, 98, 114, 130, 9, 10,
    22, 23, 24, 25, 26, 37, 38, 39, 40, 41, 42, 52, 53, 54, 55, 56, 57, 58, 67, 68, 69, 70, 71, 72, 73, 74, 83, 84, 85,
    86, 87, 88, 89, 90, 99, 100, 101, 102, 103, 104, 105, 106, 115, 116, 117, 118, 119, 120, 121, 122, 131, 132, 133,
    134, 135, 136, 137, 138, 146, 147, 148, 149, 150, 151, 152, 153, 154, 162, 163, 164, 165, 166, 167, 168, 169, 170,
    178, 179, 180, 181, 182, 183, 184, 185, 186, 194, 195, 196, 197, 198, 199, 200, 201, 202, 210, 211, 212, 213, 214,
    215, 216, 217, 218, 225, 226, 227, 228, 229, 230, 231, 232, 233, 234, 241, 242, 243, 244, 245, 246, 247, 248, 249,
    250, 255, 196, 0, 31, 1, 0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 255,
    196, 0, 181, 17, 0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 119, 0, 1, 2, 3, 17, 4, 5, 33, 49, 6, 18, 65, 81, 7,
    97, 113, 19, 34, 50, 129, 8, 20, 66, 145, 161, 177, 193, 9, 35, 51, 82, 240, 21, 98, 114, 209, 10, 22, 36, 52, 225,
    37, 241, 23, 24, 25, 26, 38, 39, 40, 41, 42, 53, 54, 55, 56, 57, 58, 67, 68, 69, 70, 71, 72, 73, 74, 83, 84, 85, 86,
    87, 88, 89, 90, 99, 100, 101, 102, 103, 104, 105, 106, 115, 116, 117, 118, 119, 120, 121, 122, 130, 131, 132, 133,
    134, 135, 136, 137, 138, 146, 147, 148, 149, 150, 151, 152, 153, 154, 162, 163, 164, 165, 166, 167, 168, 169, 170,
    178, 179, 180, 181, 182, 183, 184, 185, 186, 194, 195, 196, 197, 198, 199, 200, 201, 202, 210, 211, 212, 213, 214,
    215, 216, 217, 218, 226, 227, 228, 229, 230, 231, 232, 233, 234, 242, 243, 244, 245, 246, 247, 248, 249, 250, 255,
    218, 0, 12, 3, 1, 0, 2, 17, 3, 17, 0, 63, 0, 242, 74, 40, 162, 191, 47, 63, 188, 15, 255, 217, 255, 216, 255, 224,
    0, 16, 74, 70, 73, 70, 0, 1, 1, 0, 0, 1, 0, 1, 0, 0, 255, 219, 0, 67, 0, 3, 2, 2, 3, 2, 2, 3, 3, 3, 3, 4, 3, 3, 4,
    5, 8, 5, 5, 4, 4, 5, 10, 7, 7, 6, 8, 12, 10, 12, 12, 11, 10, 11, 11, 13, 14, 18, 16, 13, 14, 17, 14, 11, 11, 16, 22,
    16, 17, 19, 20, 21, 21, 21, 12, 15, 23, 24, 22, 20, 24, 18, 20, 21, 20, 255, 219, 0, 67, 1, 3, 4, 4, 5, 4, 5, 9, 5,
    5, 9, 20, 13, 11, 13, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20,
    20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 20, 255,
    192, 0, 17, 8, 0, 8, 0, 16, 3, 1, 34, 0, 2, 17, 1, 3, 17, 1, 255, 196, 0, 31, 0, 0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0,
    0, 0, 0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 255, 196, 0, 181, 16, 0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0,
    0, 1, 125, 1, 2, 3, 0, 4, 17, 5, 18, 33, 49, 65, 6, 19, 81, 97, 7, 34, 113, 20, 50, 129, 145, 161, 8, 35, 66, 177,
    193, 21, 82, 209, 240, 36, 51, 98, 114, 130, 9, 10, 22, 23, 24, 25, 26, 37, 38, 39, 40, 41, 42, 52, 53, 54, 55, 56,
    57, 58, 67, 68, 69, 70, 71, 72, 73, 74, 83, 84, 85, 86, 87, 88, 89, 90, 99, 100, 101, 102, 103, 104, 105, 106, 115,
    116, 117, 118, 119, 120, 121, 122, 131, 132, 133, 134, 135, 136, 137, 138, 146, 147, 148, 149, 150, 151, 152, 153,
    154, 162, 163, 164, 165, 166, 167, 168, 169, 170, 178, 179, 180, 181, 182, 183, 184, 185, 186, 194, 195, 196, 197,
    198, 199, 200, 201, 202, 210, 211, 212, 213, 214, 215, 216, 217, 218, 225, 226, 227, 228, 229, 230, 231, 232, 233,
    234, 241, 242, 243, 244, 245, 246, 247, 248, 249, 250, 255, 196, 0, 31, 1, 0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0,
    0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 255, 196, 0, 181, 17, 0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2,
    119, 0, 1, 2, 3, 17, 4, 5, 33, 49, 6, 18, 65, 81, 7, 97, 113, 19, 34, 50, 129, 8, 20, 66, 145, 161, 177, 193, 9, 35,
    51, 82, 240, 21, 98, 114, 209, 10, 22, 36, 52, 225, 37, 241, 23, 24, 25, 26, 38, 39, 40, 41, 42, 53, 54, 55, 56, 57,
    58, 67, 68, 69, 70, 71, 72, 73, 74, 83, 84, 85, 86, 87, 88, 89, 90, 99, 100, 101, 102, 103, 104, 105, 106, 115, 116,
    117, 118, 119, 120, 121, 122, 130, 131, 132, 133, 134, 135, 136, 137, 138, 146, 147, 148, 149, 150, 151, 152, 153,
    154, 162, 163, 164, 165, 166, 167, 168, 169, 170, 178, 179, 180, 181, 182, 183, 184, 185, 186, 194, 195, 196, 197,
    198, 199, 200, 201, 202, 210, 211, 212, 213, 214, 215, 216, 217, 218, 226, 227, 228, 229, 230, 231, 232, 233, 234,
    242, 243, 244, 245, 246, 247, 248, 249, 250, 255, 218, 0, 12, 3, 1, 0, 2, 17, 3, 17, 0, 63, 0, 236, 40, 162, 138,
    254, 95, 63, 141, 207, 255, 217
  ]);
  const pktJpg = buildPacket(1, 2, 1, 102, 16, 16, 11111, mjpegSlices);
  const jpgLen = dec.copyPacket(pktJpg.buffer);
  const jpgHdr = dec.parseHeader(jpgLen);
  assert.strictEqual(jpgHdr.codec, 2);
  const sw = dec.decodeSoftware(2, 16, 16, jpgHdr.payloadLen);
  assert.ok(sw && sw.format === 'yuv420');
  /* Top slice is red (Y~94, U~98, V~218); bottom slice is green (Y~146, U~68, V~53) */
  assert.ok(sw.y[4 * 16 + 4] >= 80 && sw.y[4 * 16 + 4] <= 110);
  assert.ok(sw.v[2 * 8 + 2] >= 200);
  assert.ok(sw.y[12 * 16 + 4] >= 130 && sw.y[12 * 16 + 4] <= 160);
  assert.ok(sw.v[6 * 8 + 2] <= 70);

  /* 5. WASM SIMD Partial Dirty-Rect MJPEG decode (HBRDP_FLAG_PARTIAL) */
  const redJpg = mjpegSlices.subarray(12, 12 + 634);   /* 16x8 red JPEG */
  const grnJpg = mjpegSlices.subarray(12 + 634, 12 + 634 + 634); /* 16x8 green JPEG */

  /* Overwrite ONLY bottom half (0, 8, 16, 8) with red -> both halves should now be red */
  const partial1 = new Uint8Array(4 + 12 + redJpg.length);
  const pdv1 = new DataView(partial1.buffer);
  pdv1.setUint16(0, 1, true); /* num_rects = 1 */
  pdv1.setUint16(2, 0, true); /* reserved */
  pdv1.setUint16(4, 0, true); /* x = 0 */
  pdv1.setUint16(6, 8, true); /* y = 8 */
  pdv1.setUint16(8, 16, true); /* w = 16 */
  pdv1.setUint16(10, 8, true); /* h = 8 */
  pdv1.setUint32(12, redJpg.length, true);
  partial1.set(redJpg, 16);

  const pktPart1 = buildPacket(1, 2, 1 << 2, 103, 16, 16, 22222, partial1);
  const pLen1 = dec.copyPacket(pktPart1.buffer);
  const pHdr1 = dec.parseHeader(pLen1);
  assert.strictEqual(pHdr1.flags, 1 << 2);
  const swP1 = dec.decodeSoftwarePartial(2, 16, 16, pHdr1.payloadLen);
  assert.ok(swP1 && swP1.format === 'yuv420');
  assert.strictEqual(swP1.rects.length, 1);
  assert.deepStrictEqual(swP1.rects[0], { x: 0, y: 8, w: 16, h: 8 });
  /* Top preserved red, bottom updated to red */
  assert.ok(swP1.v[2 * 8 + 2] >= 200);
  assert.ok(swP1.v[6 * 8 + 2] >= 200);

  /* Overwrite ONLY top half (0, 0, 16, 8) with green -> top green, bottom preserved red */
  const partial2 = new Uint8Array(4 + 12 + grnJpg.length);
  const pdv2 = new DataView(partial2.buffer);
  pdv2.setUint16(0, 1, true);
  pdv2.setUint16(2, 0, true);
  pdv2.setUint16(4, 0, true);
  pdv2.setUint16(6, 0, true);
  pdv2.setUint16(8, 16, true);
  pdv2.setUint16(10, 8, true);
  pdv2.setUint32(12, grnJpg.length, true);
  partial2.set(grnJpg, 16);

  const pktPart2 = buildPacket(1, 2, 1 << 2, 104, 16, 16, 33333, partial2);
  const pLen2 = dec.copyPacket(pktPart2.buffer);
  const pHdr2 = dec.parseHeader(pLen2);
  const swP2 = dec.decodeSoftwarePartial(2, 16, 16, pHdr2.payloadLen);
  assert.ok(swP2 && swP2.rects.length === 1);
  assert.ok(swP2.v[2 * 8 + 2] <= 70);  /* top is now green */
  assert.ok(swP2.v[6 * 8 + 2] >= 200); /* bottom stayed red */

  /* Reject out-of-bounds partial rect */
  const badPart = new Uint8Array(partial2);
  new DataView(badPart.buffer).setUint16(4, 8, true); /* x=8, w=16 > 16 */
  const pktBad = buildPacket(1, 2, 1 << 2, 105, 16, 16, 44444, badPart);
  const bLen = dec.copyPacket(pktBad.buffer);
  const bHdr = dec.parseHeader(bLen);
  assert.strictEqual(dec.decodeSoftwarePartial(2, 16, 16, bHdr.payloadLen), null);

  /* 6. DHT cache persistence & repeated multi-slice decode stability */
  const refLen = dec.copyPacket(pktJpg.buffer);
  const refHdr = dec.parseHeader(refLen);
  const refSw = dec.decodeSoftware(2, 16, 16, refHdr.payloadLen);
  const refY = new Uint8Array(refSw.y);
  const refU = new Uint8Array(refSw.u);
  const refV = new Uint8Array(refSw.v);
  for (let rep = 0; rep < 5; rep++) {
    const rLen = dec.copyPacket(pktJpg.buffer);
    const rHdr = dec.parseHeader(rLen);
    const rSw = dec.decodeSoftware(2, 16, 16, rHdr.payloadLen);
    assert.ok(rSw && rSw.format === 'yuv420');
    assert.strictEqual(Buffer.compare(refY, Buffer.from(rSw.y)), 0);
    assert.strictEqual(Buffer.compare(refU, Buffer.from(rSw.u)), 0);
    assert.strictEqual(Buffer.compare(refV, Buffer.from(rSw.v)), 0);
  }

  /* Reject corrupt/truncated JPEG cleanly even after valid tables are cached */
  const badJpg = new Uint8Array([0xFF, 0xD8, 0xFF, 0xD9]);
  const pktBadJpg = buildPacket(1, 2, 1, 106, 16, 16, 55555, badJpg);
  const bjLen = dec.copyPacket(pktBadJpg.buffer);
  const bjHdr = dec.parseHeader(bjLen);
  assert.strictEqual(dec.decodeSoftware(2, 16, 16, bjHdr.payloadLen), null);

  console.log('ALL WASM SIMD TESTS PASSED');
})();
