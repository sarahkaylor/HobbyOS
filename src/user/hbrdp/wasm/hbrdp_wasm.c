#include <stdint.h>
#include <stddef.h>
#include <wasm_simd128.h>

#define WASM_EXPORT __attribute__((visibility("default")))

/* ---- Minimal freestanding bump/pool allocator backed by wasm memory.grow ---- */
extern unsigned char __heap_base;
static uintptr_t g_heap_ptr = 0;
static uintptr_t g_heap_end = 0;

static void heap_init(void) {
    if (g_heap_ptr == 0) {
        g_heap_ptr = ((uintptr_t)&__heap_base + 15u) & ~(uintptr_t)15u;
        g_heap_end = (uintptr_t)__builtin_wasm_memory_size(0) * 65536u;
    }
}

WASM_EXPORT
void* hbrdp_alloc(uint32_t size) {
    heap_init();
    uint32_t aligned = (size + 15u) & ~15u;
    if (aligned == 0) aligned = 16u;
    if (g_heap_ptr + aligned > g_heap_end) {
        uint32_t need = (uint32_t)((g_heap_ptr + aligned) - g_heap_end);
        uint32_t pages = (need + 65535u) / 65536u;
        if (pages < 16u) pages = 16u;
        int32_t prev = __builtin_wasm_memory_grow(0, pages);
        if (prev < 0) return NULL;
        g_heap_end = (uintptr_t)__builtin_wasm_memory_size(0) * 65536u;
    }
    void* p = (void*)g_heap_ptr;
    g_heap_ptr += aligned;
    return p;
}

WASM_EXPORT
void hbrdp_free(void* ptr) {
    (void)ptr;
    /* Persistent buffers are allocated once at init; transient scratch uses reset. */
}

WASM_EXPORT
uintptr_t hbrdp_heap_mark(void) {
    heap_init();
    return g_heap_ptr;
}

WASM_EXPORT
void hbrdp_heap_reset(uintptr_t mark) {
    if (mark >= (uintptr_t)&__heap_base && mark <= g_heap_ptr) {
        g_heap_ptr = mark;
    }
}

/* ---- SIMD Memory Utilities ---- */
WASM_EXPORT
void hbrdp_memcpy_simd(uint8_t* dst, const uint8_t* src, uint32_t len) {
    uint32_t i = 0;
    if ((((uintptr_t)dst ^ (uintptr_t)src) & 15u) == 0) {
        while (i + 64u <= len) {
            v128_t v0 = wasm_v128_load(src + i);
            v128_t v1 = wasm_v128_load(src + i + 16u);
            v128_t v2 = wasm_v128_load(src + i + 32u);
            v128_t v3 = wasm_v128_load(src + i + 48u);
            wasm_v128_store(dst + i, v0);
            wasm_v128_store(dst + i + 16u, v1);
            wasm_v128_store(dst + i + 32u, v2);
            wasm_v128_store(dst + i + 48u, v3);
            i += 64u;
        }
    }
    while (i + 16u <= len) {
        wasm_v128_store(dst + i, wasm_v128_load(src + i));
        i += 16u;
    }
    while (i < len) {
        dst[i] = src[i];
        i++;
    }
}

WASM_EXPORT
void hbrdp_memset_simd(uint8_t* dst, uint8_t val, uint32_t len) {
    v128_t v = wasm_i8x16_splat((int8_t)val);
    uint32_t i = 0;
    while (i + 16u <= len) {
        wasm_v128_store(dst + i, v);
        i += 16u;
    }
    while (i < len) {
        dst[i] = val;
        i++;
    }
}

static uint32_t mem_eq(const uint8_t* a, const uint8_t* b, uint32_t len) {
    for (uint32_t i = 0; i < len; i++) {
        if (a[i] != b[i]) return 0;
    }
    return 1;
}

/* ---- Version & Capabilities ---- */
WASM_EXPORT
uint32_t hbrdp_wasm_version(void) {
    return 0x00010000u;
}

WASM_EXPORT
uint32_t hbrdp_has_simd(void) {
    v128_t a = wasm_i32x4_const(1, 2, 3, 4);
    v128_t b = wasm_i32x4_const(10, 20, 30, 40);
    v128_t c = wasm_i32x4_add(a, b);
    return (uint32_t)(wasm_i32x4_extract_lane(c, 0) == 11);
}

/* ---- Binary Protocol Header Parser (Locked Contract B, 24 bytes LE) ---- */
typedef struct {
    uint32_t type;
    uint32_t codec;
    uint32_t flags;
    uint32_t reserved;
    uint32_t seq;
    uint32_t width;
    uint32_t height;
    uint32_t ts_lo;
    uint32_t ts_hi;
    uint32_t payload_len;
} HbrdpParsedHeader;

static inline uint16_t read_le16(const uint8_t* p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t read_le32(const uint8_t* p) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

WASM_EXPORT
int32_t hbrdp_parse_header(const uint8_t* pkt, uint32_t pkt_len, HbrdpParsedHeader* out) {
    if (!pkt || !out || pkt_len < 24u) return -1;
    uint32_t payload_len = read_le32(pkt + 20);
    if (payload_len > pkt_len - 24u) return -2;

    out->type = pkt[0];
    out->codec = pkt[1];
    out->flags = pkt[2];
    out->reserved = pkt[3];
    out->seq = read_le32(pkt + 4);
    out->width = read_le16(pkt + 8);
    out->height = read_le16(pkt + 10);
    out->ts_lo = read_le32(pkt + 12);
    out->ts_hi = read_le32(pkt + 16);
    out->payload_len = payload_len;
    return 0;
}

/* ---- H.264 Annex-B SIMD NAL Scanner & AVCC Framer ---- */
#define MAX_PARAM_SET_LEN 512u

static uint8_t g_sps[MAX_PARAM_SET_LEN];
static uint32_t g_sps_len = 0;
static uint8_t g_pps[MAX_PARAM_SET_LEN];
static uint32_t g_pps_len = 0;

typedef struct {
    uint32_t avcc_len;
    uint32_t nal_count;
    uint32_t is_keyframe;
    uint32_t has_sps;
    uint32_t has_pps;
    uint32_t config_changed;
    uint32_t has_vcl;
    uint32_t profile_idc;
    uint32_t profile_compat;
    uint32_t level_idc;
} HbrdpH264Info;

WASM_EXPORT
void hbrdp_h264_reset(void) {
    g_sps_len = 0;
    g_pps_len = 0;
}

/* SIMD-accelerated search for next Annex-B start code (00 00 01 or 00 00 00 01).
 * Returns index of first 0x00 byte of start code, or `len` if not found.
 * Sets *sc_len_out to 3 or 4. */
static uint32_t find_start_code_simd(const uint8_t* data, uint32_t start, uint32_t len, uint32_t* sc_len_out) {
    v128_t zero = wasm_i8x16_const(0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    uint32_t i = start;

    while (i + 19u <= len) {
        v128_t chunk = wasm_v128_load(data + i);
        uint32_t mask = (uint32_t)wasm_i8x16_bitmask(wasm_i8x16_eq(chunk, zero));
        while (mask != 0u) {
            uint32_t bit = (uint32_t)__builtin_ctz(mask);
            uint32_t pos = i + bit;
            if (pos + 2u < len && data[pos + 1u] == 0u) {
                if (data[pos + 2u] == 1u) {
                    *sc_len_out = 3u;
                    return pos;
                }
                if (pos + 3u < len && data[pos + 2u] == 0u && data[pos + 3u] == 1u) {
                    *sc_len_out = 4u;
                    return pos;
                }
            }
            mask &= mask - 1u;
        }
        i += 16u;
    }

    while (i + 2u < len) {
        if (data[i] == 0u && data[i + 1u] == 0u) {
            if (data[i + 2u] == 1u) {
                *sc_len_out = 3u;
                return i;
            }
            if (i + 3u < len && data[i + 2u] == 0u && data[i + 3u] == 1u) {
                *sc_len_out = 4u;
                return i;
            }
        }
        i++;
    }

    *sc_len_out = 0u;
    return len;
}

WASM_EXPORT
int32_t hbrdp_h264_parse_annexb(const uint8_t* data, uint32_t len,
                                uint8_t* avcc_out, uint32_t avcc_cap,
                                uint32_t strip_param_sets,
                                HbrdpH264Info* info_out) {
    if (!data || !info_out) return -1;
    hbrdp_memset_simd((uint8_t*)info_out, 0, sizeof(HbrdpH264Info));

    uint32_t sc_len = 0;
    uint32_t pos = find_start_code_simd(data, 0, len, &sc_len);
    if (pos >= len) return -2;

    uint32_t out_pos = 0;
    while (pos < len) {
        uint32_t nal_start = pos + sc_len;
        if (nal_start >= len) break;

        uint32_t next_sc_len = 0;
        uint32_t next_pos = find_start_code_simd(data, nal_start, len, &next_sc_len);
        uint32_t nal_end = next_pos;

        /* Trim trailing zero bytes before next start code if 4-byte code overlapped */
        while (nal_end > nal_start && data[nal_end - 1u] == 0u && next_pos < len) {
            nal_end--;
        }

        uint32_t nal_len = nal_end - nal_start;
        if (nal_len > 0u) {
            uint8_t nal_type = data[nal_start] & 0x1Fu;
            info_out->nal_count++;

            int write_nal = 1;
            if (nal_type == 7u) {
                info_out->has_sps = 1u;
                if (nal_len <= MAX_PARAM_SET_LEN) {
                    if (nal_len != g_sps_len || !mem_eq(g_sps, data + nal_start, nal_len)) {
                        hbrdp_memcpy_simd(g_sps, data + nal_start, nal_len);
                        g_sps_len = nal_len;
                        info_out->config_changed = 1u;
                    }
                }
                if (strip_param_sets) write_nal = 0;
            } else if (nal_type == 8u) {
                info_out->has_pps = 1u;
                if (nal_len <= MAX_PARAM_SET_LEN) {
                    if (nal_len != g_pps_len || !mem_eq(g_pps, data + nal_start, nal_len)) {
                        hbrdp_memcpy_simd(g_pps, data + nal_start, nal_len);
                        g_pps_len = nal_len;
                        info_out->config_changed = 1u;
                    }
                }
                if (strip_param_sets) write_nal = 0;
            } else if (nal_type == 5u) {
                info_out->is_keyframe = 1u;
                info_out->has_vcl = 1u;
            } else if (nal_type >= 1u && nal_type <= 4u) {
                info_out->has_vcl = 1u;
            } else if (nal_type == 9u && strip_param_sets) {
                /* AUD is unnecessary in AVCC sample */
                write_nal = 0;
            }

            if (write_nal && avcc_out) {
                if (out_pos + 4u + nal_len > avcc_cap) return -3;
                avcc_out[out_pos + 0u] = (uint8_t)((nal_len >> 24) & 0xFFu);
                avcc_out[out_pos + 1u] = (uint8_t)((nal_len >> 16) & 0xFFu);
                avcc_out[out_pos + 2u] = (uint8_t)((nal_len >> 8) & 0xFFu);
                avcc_out[out_pos + 3u] = (uint8_t)(nal_len & 0xFFu);
                hbrdp_memcpy_simd(avcc_out + out_pos + 4u, data + nal_start, nal_len);
                out_pos += 4u + nal_len;
            }
        }

        pos = next_pos;
        sc_len = next_sc_len;
    }

    if (g_sps_len >= 4u) {
        info_out->profile_idc = g_sps[1];
        info_out->profile_compat = g_sps[2];
        info_out->level_idc = g_sps[3];
    }
    info_out->avcc_len = out_pos;
    return (int32_t)out_pos;
}

WASM_EXPORT
int32_t hbrdp_h264_has_params(void) {
    return (g_sps_len >= 4u && g_pps_len >= 1u) ? 1 : 0;
}

WASM_EXPORT
int32_t hbrdp_h264_build_avcc(uint8_t* out, uint32_t cap) {
    if (!out || g_sps_len < 4u || g_pps_len < 1u) return -1;
    uint32_t need = 11u + g_sps_len + g_pps_len;
    if (cap < need) return -2;

    uint32_t o = 0;
    out[o++] = 1u;            /* configurationVersion */
    out[o++] = g_sps[1];      /* AVCProfileIndication */
    out[o++] = g_sps[2];      /* profile_compatibility */
    out[o++] = g_sps[3];      /* AVCLevelIndication */
    out[o++] = 0xFFu;         /* lengthSizeMinusOne = 3 (4-byte) */
    out[o++] = 0xE1u;         /* numOfSequenceParameterSets = 1 */
    out[o++] = (uint8_t)((g_sps_len >> 8) & 0xFFu);
    out[o++] = (uint8_t)(g_sps_len & 0xFFu);
    hbrdp_memcpy_simd(out + o, g_sps, g_sps_len);
    o += g_sps_len;
    out[o++] = 1u;            /* numOfPictureParameterSets = 1 */
    out[o++] = (uint8_t)((g_pps_len >> 8) & 0xFFu);
    out[o++] = (uint8_t)(g_pps_len & 0xFFu);
    hbrdp_memcpy_simd(out + o, g_pps, g_pps_len);
    o += g_pps_len;
    return (int32_t)o;
}

static char hex_nibble(uint8_t v) {
    v &= 0x0Fu;
    return (v < 10u) ? (char)('0' + v) : (char)('a' + (v - 10u));
}

WASM_EXPORT
int32_t hbrdp_h264_get_codec_string(uint8_t* out, uint32_t cap) {
    if (!out || cap < 12u || g_sps_len < 4u) return -1;
    out[0] = 'a'; out[1] = 'v'; out[2] = 'c'; out[3] = '1'; out[4] = '.';
    out[5]  = (uint8_t)hex_nibble(g_sps[1] >> 4);
    out[6]  = (uint8_t)hex_nibble(g_sps[1]);
    out[7]  = (uint8_t)hex_nibble(g_sps[2] >> 4);
    out[8]  = (uint8_t)hex_nibble(g_sps[2]);
    out[9]  = (uint8_t)hex_nibble(g_sps[3] >> 4);
    out[10] = (uint8_t)hex_nibble(g_sps[3]);
    out[11] = 0;
    return 11;
}

/* ---- Stats Ring (128-entry rolling telemetry) ---- */
#define STATS_RING_SIZE 128u

typedef struct {
    double recv_ms;
    double decode_ms;
    uint32_t seq;
    uint32_t bytes;
    uint32_t is_keyframe;
    uint32_t valid;
} StatsEntry;

typedef struct {
    double fps;
    double avg_decode_ms;
    double p95_decode_ms;
    double bitrate_mbps;
    uint32_t count_1s;
    uint32_t keyframes_1s;
} HbrdpStatsSummary;

static StatsEntry g_stats_ring[STATS_RING_SIZE];
static uint32_t g_stats_idx = 0;

WASM_EXPORT
void hbrdp_stats_reset(void) {
    hbrdp_memset_simd((uint8_t*)g_stats_ring, 0, sizeof(g_stats_ring));
    g_stats_idx = 0;
}

WASM_EXPORT
void hbrdp_stats_record(uint32_t seq, double recv_ms, double decode_ms, uint32_t bytes, uint32_t is_keyframe) {
    StatsEntry* e = &g_stats_ring[g_stats_idx & (STATS_RING_SIZE - 1u)];
    e->recv_ms = recv_ms;
    e->decode_ms = decode_ms;
    e->seq = seq;
    e->bytes = bytes;
    e->is_keyframe = is_keyframe;
    e->valid = 1u;
    g_stats_idx++;
}

WASM_EXPORT
void hbrdp_stats_compute(double now_ms, HbrdpStatsSummary* out) {
    if (!out) return;
    double cutoff = now_ms - 1000.0;
    uint32_t count = 0;
    uint32_t kfs = 0;
    uint64_t total_bytes = 0;
    double sum_dec = 0.0;
    double min_ts = now_ms;
    double max_ts = 0.0;
    double decs[STATS_RING_SIZE];

    for (uint32_t i = 0; i < STATS_RING_SIZE; i++) {
        const StatsEntry* e = &g_stats_ring[i];
        if (!e->valid || e->recv_ms < cutoff) continue;
        decs[count++] = e->decode_ms;
        sum_dec += e->decode_ms;
        total_bytes += e->bytes;
        if (e->is_keyframe) kfs++;
        if (e->recv_ms < min_ts) min_ts = e->recv_ms;
        if (e->recv_ms > max_ts) max_ts = e->recv_ms;
    }

    if (count == 0u) {
        out->fps = 0.0;
        out->avg_decode_ms = 0.0;
        out->p95_decode_ms = 0.0;
        out->bitrate_mbps = 0.0;
        out->count_1s = 0u;
        out->keyframes_1s = 0u;
        return;
    }

    /* Insertion sort for p95 decode latency (<= 128 elements) */
    for (uint32_t i = 1; i < count; i++) {
        double key = decs[i];
        int32_t j = (int32_t)i - 1;
        while (j >= 0 && decs[j] > key) {
            decs[j + 1] = decs[j];
            j--;
        }
        decs[j + 1] = key;
    }

    double span_s = (max_ts > min_ts) ? ((max_ts - min_ts) / 1000.0) : 1.0;
    if (span_s < 0.2) span_s = 1.0;

    out->fps = (double)count;
    out->avg_decode_ms = sum_dec / (double)count;
    uint32_t p95_idx = (count * 95u) / 100u;
    if (p95_idx >= count) p95_idx = count - 1u;
    out->p95_decode_ms = decs[p95_idx];
    out->bitrate_mbps = ((double)total_bytes * 8.0) / 1000000.0;
    out->count_1s = count;
    out->keyframes_1s = kfs;
}

/* ---- SIMD Pixel Conversion Kernels ---- */
/* Swizzle BGRA -> RGBA (sets alpha=255) 4 pixels at a time via v128 shuffle */
WASM_EXPORT
void hbrdp_simd_bgra_to_rgba(const uint8_t* src, uint8_t* dst, uint32_t num_pixels) {
    uint32_t i = 0;
    v128_t alpha_mask = wasm_i32x4_splat((int32_t)0xFF000000u);
    while (i + 4u <= num_pixels) {
        v128_t v = wasm_v128_load(src + i * 4u);
        v128_t swapped = wasm_i8x16_shuffle(v, v,
            2, 1, 0, 3,
            6, 5, 4, 7,
            10, 9, 8, 11,
            14, 13, 12, 15);
        swapped = wasm_v128_or(swapped, alpha_mask);
        wasm_v128_store(dst + i * 4u, swapped);
        i += 4u;
    }
    while (i < num_pixels) {
        uint32_t off = i * 4u;
        dst[off + 0u] = src[off + 2u];
        dst[off + 1u] = src[off + 1u];
        dst[off + 2u] = src[off + 0u];
        dst[off + 3u] = 255u;
        i++;
    }
}

/* Fast SIMD frame checksum (detects unique frames in WASM without JS loops) */
WASM_EXPORT
uint32_t hbrdp_simd_checksum32(const uint8_t* buf, uint32_t len) {
    v128_t acc = wasm_i32x4_const(0, 0, 0, 0);
    v128_t mul = wasm_i32x4_splat(0x9e3779b1);
    uint32_t i = 0;
    while (i + 16u <= len) {
        v128_t v = wasm_v128_load(buf + i);
        acc = wasm_i32x4_add(wasm_v128_xor(acc, v), mul);
        i += 16u;
    }
    uint32_t h = (uint32_t)wasm_i32x4_extract_lane(acc, 0) ^
                 (uint32_t)wasm_i32x4_extract_lane(acc, 1) ^
                 (uint32_t)wasm_i32x4_extract_lane(acc, 2) ^
                 (uint32_t)wasm_i32x4_extract_lane(acc, 3);
    while (i < len) {
        h = (h * 16777619u) ^ buf[i];
        i++;
    }
    return h;
}

extern int32_t hbrdp_mjpeg_slices_decode(uint32_t width, uint32_t height,
                                         const uint8_t* payload, uint32_t payload_len,
                                         uint8_t* out_buf, uint32_t out_cap);
extern int32_t hbrdp_mjpeg_rects_decode(uint32_t width, uint32_t height,
                                        const uint8_t* payload, uint32_t payload_len,
                                        uint8_t* out_buf, uint32_t out_cap,
                                        uint16_t* out_rects, uint32_t max_rects);

/* Software fallback decoder entry point:
 * codec == 2 (MJPEG_SLICES): decodes multi-slice JPEG into planar YUV420 (returns 1).
 * Returns < 0 on unsupported codec or error. */
WASM_EXPORT
int32_t hbrdp_sw_decode(uint32_t codec, uint32_t width, uint32_t height,
                        const uint8_t* payload, uint32_t payload_len,
                        uint8_t* out_buf, uint32_t out_cap) {
    if (codec == 2u) {
        return hbrdp_mjpeg_slices_decode(width, height, payload, payload_len, out_buf, out_cap);
    }
    return -100;
}

/* Partial dirty-rect MJPEG decoder entry point:
 * Decodes dirty rects in-place into persistent YUV420 canvas in out_buf.
 * Returns number of decoded rects (> 0) on success, < 0 on error. */
WASM_EXPORT
int32_t hbrdp_sw_decode_partial(uint32_t codec, uint32_t width, uint32_t height,
                                const uint8_t* payload, uint32_t payload_len,
                                uint8_t* out_buf, uint32_t out_cap,
                                uint16_t* out_rects, uint32_t max_rects) {
    if (codec == 2u) {
        return hbrdp_mjpeg_rects_decode(width, height, payload, payload_len,
                                        out_buf, out_cap, out_rects, max_rects);
    }
    return -100;
}
