#include <stdint.h>
#include <stddef.h>
#include <wasm_simd128.h>

/* ---- Fast WASM SIMD Baseline JPEG & MJPEG_SLICES Decoder ----
 * Decodes 4:2:0 / 4:2:2 / 4:4:4 / Grayscale baseline JPEGs (and
 * CODEC_MJPEG_SLICES strips) into planar YUV420 (or RGBA if needed)
 * using wasm_simd128 32-bit exact IJG islow 8x8 IDCT.
 */

static const uint8_t ZIGZAG[64] = {
     0,  1,  8, 16,  9,  2,  3, 10,
    17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34,
    27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36,
    29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46,
    53, 60, 61, 54, 47, 55, 62, 63
};

#define FAST_BITS 10
#define FAST_MASK ((1u << FAST_BITS) - 1u)

typedef struct {
    int16_t fast[1 << FAST_BITS]; /* >= 0: (len << 8) | sym; -1: slow path */
    uint32_t maxcode[18];
    int32_t delta[17];
    uint8_t size[257];
    uint8_t value[256];
    uint8_t valid;
} HuffTable;

typedef struct {
    uint8_t id;
    uint8_t h;
    uint8_t v;
    uint8_t qid;
    uint8_t dc_tbl;
    uint8_t ac_tbl;
    int32_t dc_pred;
} JpegComp;

typedef struct {
    const uint8_t* src;
    uint32_t len;
    uint32_t pos;
    uint32_t bitbuf;
    int32_t bitcnt;
    int32_t marker;

    uint16_t width;
    uint16_t height;
    uint16_t restart_interval;
    uint8_t num_comp;
    uint8_t max_h;
    uint8_t max_v;

    uint16_t quant[4][64];
    uint8_t quant_valid[4];
    HuffTable dc_huff[4];
    HuffTable ac_huff[4];
    JpegComp comp[4];
} JpegDec;

/* Reuse a single static JpegDec (~24KB) so zero per-frame heap allocs */
static JpegDec g_jdec;

static void mem_zero(void* dst, uint32_t bytes) {
    v128_t z = wasm_i8x16_const(0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0);
    uint8_t* p = (uint8_t*)dst;
    uint32_t i = 0;
    while (i + 16u <= bytes) {
        wasm_v128_store(p + i, z);
        i += 16u;
    }
    while (i < bytes) p[i++] = 0;
}

/* ---- SIMD 8x8 IJG Integer IDCT (13-bit fixed point) ---- */
#define FIX_0_298631336 2446
#define FIX_0_390180644 3196
#define FIX_0_541196100 4433
#define FIX_0_765366865 6270
#define FIX_0_899976223 7373
#define FIX_1_175875602 9633
#define FIX_1_501321110 12299
#define FIX_1_847759065 15137
#define FIX_1_961570560 16069
#define FIX_2_053119869 16819
#define FIX_2_562915447 20995
#define FIX_3_072711026 25172

static inline v128_t vm_mul(v128_t a, int32_t c) {
    return wasm_i32x4_mul(a, wasm_i32x4_splat(c));
}

#define IDCT_1D_STEP(d0, d1, d2, d3, d4, d5, d6, d7, o0, o1, o2, o3, o4, o5, o6, o7, round_v, shift) do { \
    v128_t _z1, _z2, _z3, _z4, _z5; \
    v128_t _t0, _t1, _t2, _t3, _t10, _t11, _t12, _t13; \
    _z2 = (d2); _z3 = (d6); \
    _z1 = vm_mul(wasm_i32x4_add(_z2, _z3), FIX_0_541196100); \
    _t2 = wasm_i32x4_add(_z1, vm_mul(_z3, -FIX_1_847759065)); \
    _t3 = wasm_i32x4_add(_z1, vm_mul(_z2, FIX_0_765366865)); \
    _z2 = (d0); _z3 = (d4); \
    _t0 = wasm_i32x4_shl(wasm_i32x4_add(_z2, _z3), 13); \
    _t1 = wasm_i32x4_shl(wasm_i32x4_sub(_z2, _z3), 13); \
    _t10 = wasm_i32x4_add(_t0, _t3); \
    _t13 = wasm_i32x4_sub(_t0, _t3); \
    _t11 = wasm_i32x4_add(_t1, _t2); \
    _t12 = wasm_i32x4_sub(_t1, _t2); \
    _t0 = (d7); _t1 = (d5); _t2 = (d3); _t3 = (d1); \
    _z1 = wasm_i32x4_add(_t0, _t3); \
    _z2 = wasm_i32x4_add(_t1, _t2); \
    _z3 = wasm_i32x4_add(_t0, _t2); \
    _z4 = wasm_i32x4_add(_t1, _t3); \
    _z5 = vm_mul(wasm_i32x4_add(_z3, _z4), FIX_1_175875602); \
    _t0 = vm_mul(_t0, FIX_0_298631336); \
    _t1 = vm_mul(_t1, FIX_2_053119869); \
    _t2 = vm_mul(_t2, FIX_3_072711026); \
    _t3 = vm_mul(_t3, FIX_1_501321110); \
    _z1 = vm_mul(_z1, -FIX_0_899976223); \
    _z2 = vm_mul(_z2, -FIX_2_562915447); \
    _z3 = wasm_i32x4_add(vm_mul(_z3, -FIX_1_961570560), _z5); \
    _z4 = wasm_i32x4_add(vm_mul(_z4, -FIX_0_390180644), _z5); \
    _t0 = wasm_i32x4_add(_t0, wasm_i32x4_add(_z1, _z3)); \
    _t1 = wasm_i32x4_add(_t1, wasm_i32x4_add(_z2, _z4)); \
    _t2 = wasm_i32x4_add(_t2, wasm_i32x4_add(_z2, _z3)); \
    _t3 = wasm_i32x4_add(_t3, wasm_i32x4_add(_z1, _z4)); \
    (o0) = wasm_i32x4_shr(wasm_i32x4_add(wasm_i32x4_add(_t10, _t3), (round_v)), (shift)); \
    (o7) = wasm_i32x4_shr(wasm_i32x4_add(wasm_i32x4_sub(_t10, _t3), (round_v)), (shift)); \
    (o1) = wasm_i32x4_shr(wasm_i32x4_add(wasm_i32x4_add(_t11, _t2), (round_v)), (shift)); \
    (o6) = wasm_i32x4_shr(wasm_i32x4_add(wasm_i32x4_sub(_t11, _t2), (round_v)), (shift)); \
    (o2) = wasm_i32x4_shr(wasm_i32x4_add(wasm_i32x4_add(_t12, _t1), (round_v)), (shift)); \
    (o5) = wasm_i32x4_shr(wasm_i32x4_add(wasm_i32x4_sub(_t12, _t1), (round_v)), (shift)); \
    (o3) = wasm_i32x4_shr(wasm_i32x4_add(wasm_i32x4_add(_t13, _t0), (round_v)), (shift)); \
    (o4) = wasm_i32x4_shr(wasm_i32x4_add(wasm_i32x4_sub(_t13, _t0), (round_v)), (shift)); \
} while (0)

#define TRANSPOSE_4X4(r0, r1, r2, r3) do { \
    v128_t _t0 = wasm_i32x4_shuffle((r0), (r1), 0, 4, 1, 5); \
    v128_t _t1 = wasm_i32x4_shuffle((r2), (r3), 0, 4, 1, 5); \
    v128_t _t2 = wasm_i32x4_shuffle((r0), (r1), 2, 6, 3, 7); \
    v128_t _t3 = wasm_i32x4_shuffle((r2), (r3), 2, 6, 3, 7); \
    (r0) = wasm_i32x4_shuffle(_t0, _t1, 0, 1, 4, 5); \
    (r1) = wasm_i32x4_shuffle(_t0, _t1, 2, 3, 6, 7); \
    (r2) = wasm_i32x4_shuffle(_t2, _t3, 0, 1, 4, 5); \
    (r3) = wasm_i32x4_shuffle(_t2, _t3, 2, 3, 6, 7); \
} while (0)

static void idct_8x8_simd(const int16_t* coef, uint8_t* out, uint32_t out_stride) {
    v128_t lo[8], hi[8];
    for (int r = 0; r < 8; r++) {
        v128_t v = wasm_v128_load(coef + r * 8);
        lo[r] = wasm_i32x4_extend_low_i16x8(v);
        hi[r] = wasm_i32x4_extend_high_i16x8(v);
    }

    v128_t rnd1 = wasm_i32x4_splat(1 << 10); /* 1 << (13 - 2 - 1) */
    IDCT_1D_STEP(lo[0], lo[1], lo[2], lo[3], lo[4], lo[5], lo[6], lo[7],
                 lo[0], lo[1], lo[2], lo[3], lo[4], lo[5], lo[6], lo[7], rnd1, 11);
    IDCT_1D_STEP(hi[0], hi[1], hi[2], hi[3], hi[4], hi[5], hi[6], hi[7],
                 hi[0], hi[1], hi[2], hi[3], hi[4], hi[5], hi[6], hi[7], rnd1, 11);

    /* Transpose 8x8 across four 4x4 blocks:
     * Top-left: lo[0..3], Top-right: hi[0..3], Bot-left: lo[4..7], Bot-right: hi[4..7].
     * After transpose:
     *   rows 0..3 columns 0..7 -> c_top[0..7] where c_top[k] holds rows 0..3 of col k
     *   rows 4..7 columns 0..7 -> c_bot[0..7] where c_bot[k] holds rows 4..7 of col k */
    TRANSPOSE_4X4(lo[0], lo[1], lo[2], lo[3]);
    TRANSPOSE_4X4(hi[0], hi[1], hi[2], hi[3]);
    TRANSPOSE_4X4(lo[4], lo[5], lo[6], lo[7]);
    TRANSPOSE_4X4(hi[4], hi[5], hi[6], hi[7]);

    v128_t rnd2 = wasm_i32x4_splat((1 << 17) + (128 << 18));
    IDCT_1D_STEP(lo[0], lo[1], lo[2], lo[3], hi[0], hi[1], hi[2], hi[3],
                 lo[0], lo[1], lo[2], lo[3], hi[0], hi[1], hi[2], hi[3], rnd2, 18);
    IDCT_1D_STEP(lo[4], lo[5], lo[6], lo[7], hi[4], hi[5], hi[6], hi[7],
                 lo[4], lo[5], lo[6], lo[7], hi[4], hi[5], hi[6], hi[7], rnd2, 18);

    /* Transpose back so each row r has [lo=cols 0..3, hi=cols 4..7] */
    TRANSPOSE_4X4(lo[0], lo[1], lo[2], lo[3]);
    TRANSPOSE_4X4(hi[0], hi[1], hi[2], hi[3]);
    TRANSPOSE_4X4(lo[4], lo[5], lo[6], lo[7]);
    TRANSPOSE_4X4(hi[4], hi[5], hi[6], hi[7]);

    for (int r = 0; r < 4; r++) {
        v128_t p0 = wasm_i16x8_narrow_i32x4(lo[r], hi[r]);
        v128_t u0 = wasm_u8x16_narrow_i16x8(p0, p0);
        wasm_v128_store64_lane(out + (uint32_t)r * out_stride, u0, 0);

        v128_t p1 = wasm_i16x8_narrow_i32x4(lo[r + 4], hi[r + 4]);
        v128_t u1 = wasm_u8x16_narrow_i16x8(p1, p1);
        wasm_v128_store64_lane(out + (uint32_t)(r + 4) * out_stride, u1, 0);
    }
}

/* ---- Huffman & Bitstream ---- */
static inline void fill_bits(JpegDec* d) {
    while (d->bitcnt <= 24) {
        uint8_t b = 0;
        if (d->pos < d->len) {
            b = d->src[d->pos++];
            if (b == 0xFFu) {
                while (d->pos < d->len && d->src[d->pos] == 0xFFu) d->pos++;
                if (d->pos < d->len) {
                    uint8_t m = d->src[d->pos++];
                    if (m != 0x00u) {
                        /* Hit a marker (likely RSTn or EOI); rewind marker and pad 0s */
                        d->pos -= 2u;
                        d->marker = m;
                        b = 0;
                        d->bitbuf |= ((uint32_t)b) << (24 - d->bitcnt);
                        d->bitcnt += 8;
                        continue;
                    }
                }
            }
        }
        d->bitbuf |= ((uint32_t)b) << (24 - d->bitcnt);
        d->bitcnt += 8;
    }
}

static inline int32_t peek_bits(JpegDec* d, int n) {
    if (d->bitcnt < n) fill_bits(d);
    return (int32_t)(d->bitbuf >> (32 - n));
}

static inline void skip_bits(JpegDec* d, int n) {
    d->bitbuf <<= n;
    d->bitcnt -= n;
}

static inline int32_t get_bits(JpegDec* d, int n) {
    if (n == 0) return 0;
    int32_t v = peek_bits(d, n);
    skip_bits(d, n);
    return v;
}

static inline int32_t huff_extend(int32_t v, int bits) {
    if (bits == 0) return 0;
    int32_t m = 1 << (bits - 1);
    return (v < m) ? (v + ((-1) << bits) + 1) : v;
}

static inline int32_t huff_decode(JpegDec* d, const HuffTable* h) {
    if (d->bitcnt < 16) fill_bits(d);
    uint32_t top = d->bitbuf >> (32 - FAST_BITS);
    int16_t f = h->fast[top];
    if (f >= 0) {
        int len = f >> 8;
        skip_bits(d, len);
        return f & 0xFF;
    }
    int k = FAST_BITS + 1;
    uint32_t code = d->bitbuf >> (32 - k);
    while (k <= 16 && code >= h->maxcode[k]) {
        k++;
        code = d->bitbuf >> (32 - k);
    }
    if (k > 16) return 0;
    skip_bits(d, k);
    int idx = (int32_t)code + h->delta[k];
    if (idx < 0 || idx >= 256) return 0;
    return h->value[idx];
}

static int build_huff_table(HuffTable* h, const uint8_t* bits16, const uint8_t* vals, int count) {
    for (int i = 0; i < (1 << FAST_BITS); i++) h->fast[i] = -1;
    uint32_t code = 0;
    int p = 0;
    for (int len = 1; len <= 16; len++) {
        h->delta[len] = p - (int32_t)code;
        for (int j = 0; j < bits16[len - 1]; j++) {
            if (p >= count || p >= 256) return -1;
            uint8_t sym = vals[p];
            h->size[p] = (uint8_t)len;
            h->value[p] = sym;
            if (len <= FAST_BITS) {
                uint32_t base = code << (FAST_BITS - len);
                uint32_t span = 1u << (FAST_BITS - len);
                int16_t entry = (int16_t)((len << 8) | sym);
                for (uint32_t s = 0; s < span; s++) {
                    h->fast[base + s] = entry;
                }
            }
            code++;
            p++;
        }
        h->maxcode[len] = code;
        code <<= 1;
    }
    h->maxcode[17] = 0xFFFFFFFFu;
    h->valid = 1;
    return 0;
}

static inline uint16_t be16(const uint8_t* p) {
    return ((uint16_t)p[0] << 8) | p[1];
}

static int parse_jpeg_headers(JpegDec* d) {
    if (d->len < 4 || d->src[0] != 0xFF || d->src[1] != 0xD8) return -1;
    d->pos = 2;
    while (d->pos + 1 < d->len) {
        if (d->src[d->pos] != 0xFF) { d->pos++; continue; }
        while (d->pos < d->len && d->src[d->pos] == 0xFF) d->pos++;
        if (d->pos >= d->len) return -2;
        uint8_t marker = d->src[d->pos++];
        if (marker == 0x00 || marker == 0xD8 || (marker >= 0xD0 && marker <= 0xD7)) continue;
        if (marker == 0xD9) return -3; /* EOI before SOS */
        if (d->pos + 2 > d->len) return -4;
        uint16_t seg_len = be16(d->src + d->pos);
        if (seg_len < 2 || d->pos + seg_len > d->len) return -5;
        const uint8_t* seg = d->src + d->pos + 2;
        uint32_t pay = seg_len - 2;
        d->pos += seg_len;

        if (marker == 0xDB) { /* DQT */
            uint32_t o = 0;
            while (o < pay) {
                uint8_t pq_tq = seg[o++];
                uint8_t pq = pq_tq >> 4;
                uint8_t tq = pq_tq & 0x0F;
                if (tq >= 4) return -6;
                if (pq == 0) {
                    if (o + 64 > pay) return -6;
                    for (int i = 0; i < 64; i++) d->quant[tq][ZIGZAG[i]] = seg[o + i];
                    o += 64;
                } else {
                    if (o + 128 > pay) return -6;
                    for (int i = 0; i < 64; i++) d->quant[tq][ZIGZAG[i]] = be16(seg + o + i * 2);
                    o += 128;
                }
                d->quant_valid[tq] = 1;
            }
        } else if (marker == 0xC0 || marker == 0xC1) { /* SOF0 / SOF1 */
            if (pay < 6 || seg[0] != 8) return -7;
            d->height = be16(seg + 1);
            d->width = be16(seg + 3);
            d->num_comp = seg[5];
            if (d->num_comp == 0 || d->num_comp > 3 || pay < (uint32_t)(6 + d->num_comp * 3)) return -7;
            d->max_h = 1;
            d->max_v = 1;
            for (int c = 0; c < d->num_comp; c++) {
                uint8_t id = seg[6 + c * 3];
                uint8_t hv = seg[7 + c * 3];
                uint8_t qid = seg[8 + c * 3];
                uint8_t h = hv >> 4;
                uint8_t v = hv & 0x0F;
                if (h == 0 || v == 0 || h > 2 || v > 2 || qid >= 4) return -7;
                d->comp[c].id = id;
                d->comp[c].h = h;
                d->comp[c].v = v;
                d->comp[c].qid = qid;
                if (h > d->max_h) d->max_h = h;
                if (v > d->max_v) d->max_v = v;
            }
        } else if (marker == 0xC4) { /* DHT */
            uint32_t o = 0;
            while (o + 17 <= pay) {
                uint8_t tc_th = seg[o++];
                uint8_t tc = tc_th >> 4;
                uint8_t th = tc_th & 0x0F;
                if (th >= 4) return -8;
                const uint8_t* bits = seg + o;
                o += 16;
                int total = 0;
                for (int i = 0; i < 16; i++) total += bits[i];
                if (o + (uint32_t)total > pay) return -8;
                HuffTable* tbl = (tc == 0) ? &d->dc_huff[th] : &d->ac_huff[th];
                if (build_huff_table(tbl, bits, seg + o, total) != 0) return -8;
                o += (uint32_t)total;
            }
        } else if (marker == 0xDD) { /* DRI */
            if (pay >= 2) d->restart_interval = be16(seg);
        } else if (marker == 0xDA) { /* SOS */
            if (pay < 1) return -9;
            uint8_t ns = seg[0];
            if (ns != d->num_comp || pay < (uint32_t)(1 + ns * 2 + 3)) return -9;
            for (int s = 0; s < ns; s++) {
                uint8_t cs = seg[1 + s * 2];
                uint8_t td_ta = seg[2 + s * 2];
                for (int c = 0; c < d->num_comp; c++) {
                    if (d->comp[c].id == cs) {
                        d->comp[c].dc_tbl = td_ta >> 4;
                        d->comp[c].ac_tbl = td_ta & 0x0F;
                    }
                }
            }
            d->bitbuf = 0;
            d->bitcnt = 0;
            d->marker = 0;
            return 0;
        }
    }
    return -10;
}

static void decode_block(JpegDec* d, JpegComp* c, int16_t* coef) {
    mem_zero(coef, 128);
    const HuffTable* dc_h = &d->dc_huff[c->dc_tbl];
    const HuffTable* ac_h = &d->ac_huff[c->ac_tbl];
    const uint16_t* q = d->quant[c->qid];

    int32_t s = huff_decode(d, dc_h);
    int32_t diff = s ? huff_extend(get_bits(d, s), s) : 0;
    c->dc_pred += diff;
    coef[0] = (int16_t)(c->dc_pred * (int32_t)q[0]);

    int k = 1;
    while (k < 64) {
        int32_t rs = huff_decode(d, ac_h);
        if (rs == 0) break; /* EOB */
        int32_t r = rs >> 4;
        int32_t sz = rs & 0x0F;
        if (sz == 0) {
            if (r == 15) {
                k += 16; /* ZRL */
                continue;
            }
            break;
        }
        k += r;
        if (k >= 64) break;
        int32_t val = huff_extend(get_bits(d, sz), sz);
        uint8_t pos = ZIGZAG[k];
        coef[pos] = (int16_t)(val * (int32_t)q[pos]);
        k++;
    }
}

static void handle_restart(JpegDec* d) {
    d->bitbuf = 0;
    d->bitcnt = 0;
    d->marker = 0;
    while (d->pos < d->len) {
        if (d->src[d->pos] == 0xFF) {
            uint32_t p = d->pos + 1;
            while (p < d->len && d->src[p] == 0xFF) p++;
            if (p < d->len && d->src[p] >= 0xD0 && d->src[p] <= 0xD7) {
                d->pos = p + 1;
                break;
            }
        }
        d->pos++;
    }
    for (int c = 0; c < 4; c++) d->comp[c].dc_pred = 0;
}

/* Decode one JPEG strip/frame directly into YUV420 planar buffers at y_offset */
static int decode_jpeg_into_yuv420(const uint8_t* jpg, uint32_t jpg_len,
                                   uint8_t* y_base, uint8_t* u_base, uint8_t* v_base,
                                   uint32_t y_stride, uint32_t uv_stride,
                                   uint32_t max_w, uint32_t max_h,
                                   uint32_t* out_w, uint32_t* out_h) {
    JpegDec* d = &g_jdec;
    mem_zero(d, sizeof(JpegDec));
    d->src = jpg;
    d->len = jpg_len;

    if (parse_jpeg_headers(d) != 0) return -1;
    uint32_t w = d->width;
    uint32_t h = d->height;
    if (w == 0 || h == 0 || w > max_w || h > max_h) return -2;
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;

    uint32_t mcu_w = (uint32_t)d->max_h * 8u;
    uint32_t mcu_h = (uint32_t)d->max_v * 8u;
    uint32_t mcus_x = (w + mcu_w - 1u) / mcu_w;
    uint32_t mcus_y = (h + mcu_h - 1u) / mcu_h;

    int16_t coef[64] __attribute__((aligned(16)));
    uint8_t blk[64] __attribute__((aligned(16)));
    uint32_t mcu_count = 0;

    for (uint32_t my = 0; my < mcus_y; my++) {
        for (uint32_t mx = 0; mx < mcus_x; mx++) {
            if (d->restart_interval && mcu_count > 0 && (mcu_count % d->restart_interval) == 0) {
                handle_restart(d);
            }
            for (uint8_t c = 0; c < d->num_comp; c++) {
                JpegComp* cp = &d->comp[c];
                for (uint8_t cv = 0; cv < cp->v; cv++) {
                    for (uint8_t ch = 0; ch < cp->h; ch++) {
                        decode_block(d, cp, coef);
                        idct_8x8_simd(coef, blk, 8);

                        if (c == 0) {
                            uint32_t bx = mx * mcu_w + (uint32_t)ch * 8u;
                            uint32_t by = my * mcu_h + (uint32_t)cv * 8u;
                            uint32_t copy_w = (bx + 8u <= w) ? 8u : (bx < w ? w - bx : 0u);
                            uint32_t copy_h = (by + 8u <= h) ? 8u : (by < h ? h - by : 0u);
                            for (uint32_t row = 0; row < copy_h; row++) {
                                uint8_t* dst = y_base + (by + row) * y_stride + bx;
                                const uint8_t* src = blk + row * 8u;
                                if (copy_w == 8u) {
                                    *(uint64_t*)dst = *(const uint64_t*)src;
                                } else {
                                    for (uint32_t col = 0; col < copy_w; col++) dst[col] = src[col];
                                }
                            }
                        } else {
                            uint8_t* plane = (c == 1) ? u_base : v_base;
                            uint32_t uv_w = (w + 1u) >> 1;
                            uint32_t uv_h = (h + 1u) >> 1;
                            if (d->max_h == 2 && d->max_v == 2 && cp->h == 1 && cp->v == 1) {
                                /* Native 4:2:0: direct 8x8 copy */
                                uint32_t bx = mx * 8u;
                                uint32_t by = my * 8u;
                                uint32_t copy_w = (bx + 8u <= uv_w) ? 8u : (bx < uv_w ? uv_w - bx : 0u);
                                uint32_t copy_h = (by + 8u <= uv_h) ? 8u : (by < uv_h ? uv_h - by : 0u);
                                for (uint32_t row = 0; row < copy_h; row++) {
                                    uint8_t* dst = plane + (by + row) * uv_stride + bx;
                                    const uint8_t* src = blk + row * 8u;
                                    if (copy_w == 8u) {
                                        *(uint64_t*)dst = *(const uint64_t*)src;
                                    } else {
                                        for (uint32_t col = 0; col < copy_w; col++) dst[col] = src[col];
                                    }
                                }
                            } else if (d->max_h == 2 && d->max_v == 1 && cp->h == 1 && cp->v == 1) {
                                /* 4:2:2 -> downsample vertically 2:1 to 4:2:0 */
                                uint32_t bx = mx * 8u;
                                uint32_t by = my * 4u;
                                for (uint32_t row = 0; row < 4u && by + row < uv_h; row++) {
                                    uint8_t* dst = plane + (by + row) * uv_stride + bx;
                                    for (uint32_t col = 0; col < 8u && bx + col < uv_w; col++) {
                                        dst[col] = (uint8_t)(((uint32_t)blk[(row * 2u) * 8u + col] +
                                                              (uint32_t)blk[(row * 2u + 1u) * 8u + col]) >> 1);
                                    }
                                }
                            } else {
                                /* 4:4:4 -> downsample 2x2 to 4:2:0 */
                                uint32_t bx = mx * 4u;
                                uint32_t by = my * 4u;
                                for (uint32_t row = 0; row < 4u && by + row < uv_h; row++) {
                                    uint8_t* dst = plane + (by + row) * uv_stride + bx;
                                    for (uint32_t col = 0; col < 4u && bx + col < uv_w; col++) {
                                        uint32_t r0 = row * 2u, c0 = col * 2u;
                                        dst[col] = (uint8_t)(((uint32_t)blk[r0 * 8u + c0] +
                                                              (uint32_t)blk[r0 * 8u + c0 + 1u] +
                                                              (uint32_t)blk[(r0 + 1u) * 8u + c0] +
                                                              (uint32_t)blk[(r0 + 1u) * 8u + c0 + 1u]) >> 2);
                                    }
                                }
                            }
                        }
                    }
                }
            }
            mcu_count++;
        }
    }

    if (d->num_comp == 1) {
        /* Grayscale: fill U/V with neutral 128 */
        uint32_t uv_h = (h + 1u) >> 1;
        uint32_t uv_w = (w + 1u) >> 1;
        for (uint32_t row = 0; row < uv_h; row++) {
            for (uint32_t col = 0; col < uv_w; col++) {
                u_base[row * uv_stride + col] = 128u;
                v_base[row * uv_stride + col] = 128u;
            }
        }
    }

    return 0;
}

static inline uint16_t le16(const uint8_t* p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t le32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* Decodes CODEC_MJPEG_SLICES (or raw single JPEG) into planar YUV420 in out_buf.
 * Returns 1 (yuv420) on success, < 0 on error. */
int32_t hbrdp_mjpeg_slices_decode(uint32_t width, uint32_t height,
                                  const uint8_t* payload, uint32_t payload_len,
                                  uint8_t* out_buf, uint32_t out_cap) {
    if (!payload || !out_buf || width == 0 || height == 0 || payload_len < 4u) return -1;
    if ((width & 1u) || (height & 1u)) return -2;

    uint32_t y_len = width * height;
    uint32_t uv_stride = width >> 1;
    uint32_t uv_len = uv_stride * (height >> 1);
    if (out_cap < y_len + uv_len * 2u) return -3;

    uint8_t* y_plane = out_buf;
    uint8_t* u_plane = out_buf + y_len;
    uint8_t* v_plane = out_buf + y_len + uv_len;

    /* Support single raw SOI JPEG fallback seamlessly */
    if (payload[0] == 0xFFu && payload[1] == 0xD8u) {
        int rc = decode_jpeg_into_yuv420(payload, payload_len,
                                         y_plane, u_plane, v_plane,
                                         width, uv_stride, width, height,
                                         NULL, NULL);
        return (rc == 0) ? 1 : rc;
    }

    uint16_t num_slices = le16(payload);
    uint16_t slice_h = le16(payload + 2);
    if (num_slices == 0 || slice_h == 0 || (slice_h & 1u)) return -4;

    uint32_t hdr_bytes = 4u + (uint32_t)num_slices * 4u;
    if (payload_len < hdr_bytes) return -5;

    uint32_t cur_off = hdr_bytes;
    uint32_t cur_y = 0;
    for (uint16_t s = 0; s < num_slices; s++) {
        uint32_t slen = le32(payload + 4u + (uint32_t)s * 4u);
        if (slen == 0 || cur_off + slen > payload_len || cur_y >= height) return -6;

        uint8_t* sy = y_plane + cur_y * width;
        uint8_t* su = u_plane + (cur_y >> 1) * uv_stride;
        uint8_t* sv = v_plane + (cur_y >> 1) * uv_stride;
        uint32_t sw = 0, sh = 0;
        int rc = decode_jpeg_into_yuv420(payload + cur_off, slen,
                                         sy, su, sv,
                                         width, uv_stride, width, height - cur_y,
                                         &sw, &sh);
        if (rc != 0) return rc;
        cur_off += slen;
        cur_y += (sh > 0 ? sh : slice_h);
    }

    return 1; /* planar YUV420 */
}

/* Decodes HBRDP_FLAG_PARTIAL MJPEG dirty-rect payload directly in-place into
 * the persistent planar YUV420 canvas in out_buf:
 *   struct hbrdp_mjpeg_rects_hdr { uint16_t num_rects, reserved; }
 *   struct hbrdp_mjpeg_rect_entry[num_rects] { uint16_t x, y, w, h; uint32_t jpeg_len; }
 *   uint8_t jpeg_bytes[sum(jpeg_len)]
 * Writes up to max_rects (x, y, w, h) tuples into out_rects (4x uint16 each).
 * Returns num_rects (> 0) on success, < 0 on error. */
int32_t hbrdp_mjpeg_rects_decode(uint32_t width, uint32_t height,
                                 const uint8_t* payload, uint32_t payload_len,
                                 uint8_t* out_buf, uint32_t out_cap,
                                 uint16_t* out_rects, uint32_t max_rects) {
    if (!payload || !out_buf || width == 0 || height == 0 || payload_len < 4u) return -1;
    if ((width & 1u) || (height & 1u)) return -2;

    uint32_t y_len = width * height;
    uint32_t uv_stride = width >> 1;
    uint32_t uv_len = uv_stride * (height >> 1);
    if (out_cap < y_len + uv_len * 2u) return -3;

    uint16_t num_rects = le16(payload);
    if (num_rects == 0 || num_rects > 16u) return -4;

    uint32_t hdr_bytes = 4u + (uint32_t)num_rects * 12u;
    if (payload_len < hdr_bytes) return -5;

    uint8_t* y_plane = out_buf;
    uint8_t* u_plane = out_buf + y_len;
    uint8_t* v_plane = out_buf + y_len + uv_len;

    uint32_t cur_off = hdr_bytes;
    for (uint16_t i = 0; i < num_rects; i++) {
        const uint8_t* ent = payload + 4u + (uint32_t)i * 12u;
        uint16_t rx = le16(ent + 0);
        uint16_t ry = le16(ent + 2);
        uint16_t rw = le16(ent + 4);
        uint16_t rh = le16(ent + 6);
        uint32_t jlen = le32(ent + 8);

        if ((rx & 1u) || (ry & 1u) || rw == 0 || rh == 0) return -6;
        if ((uint32_t)rx + rw > width || (uint32_t)ry + rh > height) return -7;
        if (jlen == 0 || cur_off + jlen > payload_len) return -8;

        uint8_t* ry_ptr = y_plane + (uint32_t)ry * width + rx;
        uint8_t* ru_ptr = u_plane + ((uint32_t)ry >> 1) * uv_stride + ((uint32_t)rx >> 1);
        uint8_t* rv_ptr = v_plane + ((uint32_t)ry >> 1) * uv_stride + ((uint32_t)rx >> 1);
        int rc = decode_jpeg_into_yuv420(payload + cur_off, jlen,
                                         ry_ptr, ru_ptr, rv_ptr,
                                         width, uv_stride, rw, rh,
                                         NULL, NULL);
        if (rc != 0) return rc;
        cur_off += jlen;

        if (out_rects && i < max_rects) {
            out_rects[i * 4u + 0u] = rx;
            out_rects[i * 4u + 1u] = ry;
            out_rects[i * 4u + 2u] = rw;
            out_rects[i * 4u + 3u] = rh;
        }
    }

    return (int32_t)num_rects;
}
