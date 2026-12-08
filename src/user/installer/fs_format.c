#include "fs_format.h"
#include "crc32c.h"
#include "ext2.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ---- Byte-wise LE helpers ---------------------------------------------- */

static inline uint16_t rd16(const uint8_t *p) {
  return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t rd32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
         ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void wr16(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static inline void wr32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
  p[2] = (uint8_t)((v >> 16) & 0xFFu);
  p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void set_err(char *err_buf, size_t err_sz, const char *msg) {
  if (err_buf && err_sz > 0 && msg) {
    snprintf(err_buf, err_sz, "%s", msg);
  }
}

/* ======================================================================== */
/* 1. Pure-C FAT16 ESP formatter & file writer                              */
/* ======================================================================== */

#define FAT_ATTR_READ_ONLY 0x01u
#define FAT_ATTR_ARCHIVE   0x20u
#define FAT_ATTR_DIRECTORY 0x10u
#define FAT_ATTR_LFN       0x0Fu

static int fat_rd_sec(const fat16_esp_vol_t *v, uint32_t sec, void *buf, uint32_t n) {
  if ((uint64_t)sec + n > v->io.nsectors) return -1;
  return v->io.read(v->io.ctx, sec, buf, n);
}

static int fat_wr_sec(const fat16_esp_vol_t *v, uint32_t sec, const void *buf, uint32_t n) {
  if ((uint64_t)sec + n > v->io.nsectors) return -1;
  return v->io.write(v->io.ctx, sec, buf, n);
}

static uint32_t cluster_to_lba(const fat16_esp_vol_t *v, uint16_t cl) {
  return v->data_lba + (uint32_t)(cl - 2u) * (uint32_t)v->spc;
}

static int fat_get_entry(const fat16_esp_vol_t *v, uint16_t cl, uint16_t *val_out) {
  if (cl >= v->total_clusters + 2u) return -1;
  uint32_t byte_off = (uint32_t)cl * 2u;
  uint32_t fat_sec = v->rsvd + (byte_off / 512u);
  uint32_t off = byte_off % 512u;
  uint8_t sec[512];
  if (fat_rd_sec(v, fat_sec, sec, 1u) != 0) return -1;
  *val_out = rd16(sec + off);
  return 0;
}

static int fat_set_entry(const fat16_esp_vol_t *v, uint16_t cl, uint16_t val) {
  if (cl >= v->total_clusters + 2u) return -1;
  uint32_t byte_off = (uint32_t)cl * 2u;
  uint32_t sec_idx = byte_off / 512u;
  uint32_t off = byte_off % 512u;
  uint8_t sec[512];
  if (fat_rd_sec(v, v->rsvd + sec_idx, sec, 1u) != 0) return -1;
  wr16(sec + off, val);
  for (uint8_t f = 0; f < v->nfats; f++) {
    uint32_t target_sec = v->rsvd + (uint32_t)f * v->spf + sec_idx;
    if (fat_wr_sec(v, target_sec, sec, 1u) != 0) return -1;
  }
  return 0;
}

static int fat_alloc_cluster(fat16_esp_vol_t *v, uint16_t *cl_out) {
  uint32_t max_cl = v->total_clusters + 2u;
  uint16_t start = v->next_free_cluster;
  if (start < 2u || (uint32_t)start >= max_cl) start = 2u;

  for (uint32_t step = 0; step < v->total_clusters; step++) {
    uint32_t cl = 2u + ((start - 2u + step) % v->total_clusters);
    uint16_t val = 0;
    if (fat_get_entry(v, (uint16_t)cl, &val) != 0) return -1;
    if (val == 0u) {
      if (fat_set_entry(v, (uint16_t)cl, 0xFFFFu) != 0) return -1;
      v->next_free_cluster = (uint16_t)((cl + 1u < max_cl) ? (cl + 1u) : 2u);
      *cl_out = (uint16_t)cl;
      return 0;
    }
  }
  return -1;
}

static void fat_free_chain(fat16_esp_vol_t *v, uint16_t cl) {
  uint32_t guard = 0;
  while (cl >= 2u && cl < 0xFFF0u && guard < v->total_clusters) {
    uint16_t nxt = 0;
    if (fat_get_entry(v, cl, &nxt) != 0) break;
    (void)fat_set_entry(v, cl, 0u);
    cl = nxt;
    guard++;
  }
}

static int fat_zero_cluster(const fat16_esp_vol_t *v, uint16_t cl) {
  uint8_t zeros[512];
  memset(zeros, 0, sizeof(zeros));
  uint32_t lba = cluster_to_lba(v, cl);
  for (uint8_t s = 0; s < v->spc; s++) {
    if (fat_wr_sec(v, lba + s, zeros, 1u) != 0) return -1;
  }
  return 0;
}

static void fat_encode_dos_datetime(uint16_t *time_out, uint16_t *date_out) {
  time_t now = time(NULL);
  struct tm tm_val;
  memset(&tm_val, 0, sizeof(tm_val));
  struct tm *t = localtime(&now);
  if (t) {
    tm_val = *t;
  } else {
    tm_val.tm_year = 126;
    tm_val.tm_mon = 0;
    tm_val.tm_mday = 1;
  }
  int yr = tm_val.tm_year + 1900;
  if (yr < 1980) yr = 1980;
  if (yr > 2107) yr = 2107;
  uint16_t d = (uint16_t)(((yr - 1980) << 9) |
                          ((tm_val.tm_mon + 1) << 5) |
                          (tm_val.tm_mday));
  uint16_t tm_dos = (uint16_t)((tm_val.tm_hour << 11) |
                               (tm_val.tm_min << 5) |
                               (tm_val.tm_sec / 2));
  *time_out = tm_dos;
  *date_out = d;
}

static int is_valid_83_char(unsigned char c) {
  if (c >= 'A' && c <= 'Z') return 1;
  if (c >= '0' && c <= '9') return 1;
  switch (c) {
  case '$': case '%': case '\'': case '-': case '_': case '@':
  case '~': case '`': case '!':  case '(': case ')': case '{':
  case '}': case '^': case '#':  case '&':
    return 1;
  default:
    return 0;
  }
}

/* Check if `name` is an exact uppercase 8.3 name (no LFN needed). */
static int fat_is_exact_83(const char *name, char short11[11]) {
  memset(short11, ' ', 11);
  if (!name || !name[0] || strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
    return 0;
  }
  const char *dot = strchr(name, '.');
  if (dot && strchr(dot + 1, '.') != NULL) return 0; /* multiple dots */
  size_t base_len = dot ? (size_t)(dot - name) : strlen(name);
  size_t ext_len = dot ? strlen(dot + 1) : 0;
  if (base_len == 0 || base_len > 8 || ext_len > 3) return 0;
  if (dot && ext_len == 0) return 0;

  for (size_t i = 0; i < base_len; i++) {
    if (!is_valid_83_char((unsigned char)name[i])) return 0;
    short11[i] = name[i];
  }
  for (size_t i = 0; i < ext_len; i++) {
    if (!is_valid_83_char((unsigned char)dot[1 + i])) return 0;
    short11[8 + i] = dot[1 + i];
  }
  return 1;
}

static uint8_t fat_lfn_checksum(const uint8_t short11[11]) {
  uint8_t sum = 0;
  for (int i = 0; i < 11; i++) {
    sum = (uint8_t)(((sum & 1u) ? 0x80u : 0u) + (sum >> 1) + short11[i]);
  }
  return sum;
}

/* Generate an 8.3 short alias for an LFN name. */
static void fat_make_short_alias(const char *name, int suffix_num, char short11[11]) {
  memset(short11, ' ', 11);
  const char *last_dot = strrchr(name, '.');
  size_t base_end = last_dot ? (size_t)(last_dot - name) : strlen(name);
  char base[8];
  size_t bn = 0;
  for (size_t i = 0; i < base_end && bn < 8; i++) {
    unsigned char c = (unsigned char)toupper((unsigned char)name[i]);
    if (is_valid_83_char(c)) {
      base[bn++] = (char)c;
    } else if (c != ' ' && c != '.') {
      base[bn++] = '_';
    }
  }
  if (bn == 0) {
    base[0] = 'F';
    bn = 1;
  }

  char suf[8];
  snprintf(suf, sizeof(suf), "~%d", suffix_num);
  size_t slen = strlen(suf);
  size_t keep = (bn + slen <= 8) ? bn : (8 - slen);
  for (size_t i = 0; i < keep; i++) short11[i] = base[i];
  for (size_t i = 0; i < slen; i++) short11[keep + i] = suf[i];

  if (last_dot && last_dot[1]) {
    size_t en = 0;
    for (size_t i = 1; last_dot[i] && en < 3; i++) {
      unsigned char c = (unsigned char)toupper((unsigned char)last_dot[i]);
      if (is_valid_83_char(c)) {
        short11[8 + en++] = (char)c;
      } else if (c != ' ') {
        short11[8 + en++] = '_';
      }
    }
  }
}

static void fat_decode_83(const uint8_t ent[32], char out[32]) {
  int pos = 0;
  int b_end = 8;
  while (b_end > 0 && ent[b_end - 1] == ' ') b_end--;
  for (int i = 0; i < b_end; i++) out[pos++] = (char)ent[i];
  int e_end = 3;
  while (e_end > 0 && ent[8 + e_end - 1] == ' ') e_end--;
  if (e_end > 0) {
    out[pos++] = '.';
    for (int i = 0; i < e_end; i++) out[pos++] = (char)ent[8 + i];
  }
  out[pos] = '\0';
}

static int ascii_casecmp(const char *a, const char *b) {
  while (*a && *b) {
    int ca = tolower((unsigned char)*a);
    int cb = tolower((unsigned char)*b);
    if (ca != cb) return ca - cb;
    a++;
    b++;
  }
  return (unsigned char)*a - (unsigned char)*b;
}

typedef struct fat_dir_loc {
  uint32_t lba;
  uint32_t off;
  uint8_t  raw[32];
} fat_dir_loc_t;

/* Enumerate directory sectors for dir_cluster (0 = root directory).
 * Callback returns 1 to stop and succeed, 0 to continue, -1 on error. */
typedef int (*fat_dir_visit_fn)(fat16_esp_vol_t *v,
                                uint32_t sec_lba,
                                uint8_t sec_buf[512],
                                void *ctx);

static int fat_walk_dir_sectors(fat16_esp_vol_t *v,
                                uint16_t dir_cluster,
                                int grow_if_needed,
                                fat_dir_visit_fn fn,
                                void *ctx) {
  uint8_t sec[512];
  if (dir_cluster == 0) {
    for (uint32_t s = 0; s < v->root_secs; s++) {
      uint32_t lba = v->root_lba + s;
      if (fat_rd_sec(v, lba, sec, 1u) != 0) return -1;
      int rc = fn(v, lba, sec, ctx);
      if (rc != 0) return rc;
    }
    return 0;
  }

  uint16_t cl = dir_cluster;
  uint32_t guard = 0;
  while (cl >= 2u && cl < 0xFFF0u && guard < v->total_clusters) {
    uint32_t base = cluster_to_lba(v, cl);
    for (uint8_t s = 0; s < v->spc; s++) {
      if (fat_rd_sec(v, base + s, sec, 1u) != 0) return -1;
      int rc = fn(v, base + s, sec, ctx);
      if (rc != 0) return rc;
    }
    uint16_t nxt = 0;
    if (fat_get_entry(v, cl, &nxt) != 0) return -1;
    if (nxt >= 0xFFF8u) {
      if (!grow_if_needed) break;
      uint16_t new_cl = 0;
      if (fat_alloc_cluster(v, &new_cl) != 0) return -1;
      if (fat_zero_cluster(v, new_cl) != 0) return -1;
      if (fat_set_entry(v, cl, new_cl) != 0) return -1;
      nxt = new_cl;
    }
    cl = nxt;
    guard++;
  }
  return 0;
}

struct dir_find_ctx {
  const char *target;
  int found;
  fat_dir_loc_t loc;
  char lfn_buf[260];
  int lfn_valid;
  uint8_t lfn_csum;
};

static void lfn_collect_piece(char *buf, size_t buf_sz, const uint8_t ent[32]) {
  uint8_t ord = (uint8_t)(ent[0] & 0x1Fu);
  if (ord == 0 || ord > 20) return;
  size_t base = (size_t)(ord - 1u) * 13u;
  static const uint8_t offs[13] = {
    1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30
  };
  for (int i = 0; i < 13; i++) {
    uint16_t ch = rd16(ent + offs[i]);
    size_t idx = base + (size_t)i;
    if (idx + 1 >= buf_sz) continue;
    if (ch == 0x0000u || ch == 0xFFFFu) {
      buf[idx] = '\0';
    } else {
      buf[idx] = (ch < 0x80u) ? (char)ch : '_';
    }
  }
}

static int dir_find_visit(fat16_esp_vol_t *v,
                          uint32_t sec_lba,
                          uint8_t sec[512],
                          void *arg) {
  (void)v;
  struct dir_find_ctx *c = (struct dir_find_ctx *)arg;
  for (uint32_t off = 0; off < 512u; off += 32u) {
    const uint8_t *e = sec + off;
    if (e[0] == 0x00u) {
      return 1; /* end of directory */
    }
    if (e[0] == 0xE5u) {
      c->lfn_valid = 0;
      continue;
    }
    if (e[11] == FAT_ATTR_LFN) {
      if (e[0] & 0x40u) {
        memset(c->lfn_buf, 0, sizeof(c->lfn_buf));
        c->lfn_valid = 1;
        c->lfn_csum = e[13];
      } else if (!c->lfn_valid || e[13] != c->lfn_csum) {
        c->lfn_valid = 0;
      }
      if (c->lfn_valid) {
        lfn_collect_piece(c->lfn_buf, sizeof(c->lfn_buf), e);
      }
      continue;
    }
    if (e[11] & 0x08u) { /* volume label */
      c->lfn_valid = 0;
      continue;
    }
    char short_name[32];
    fat_decode_83(e, short_name);
    int match = 0;
    if (c->lfn_valid && fat_lfn_checksum(e) == c->lfn_csum) {
      if (ascii_casecmp(c->lfn_buf, c->target) == 0) match = 1;
    }
    if (!match && ascii_casecmp(short_name, c->target) == 0) match = 1;
    c->lfn_valid = 0;
    if (match) {
      c->found = 1;
      c->loc.lba = sec_lba;
      c->loc.off = off;
      memcpy(c->loc.raw, e, 32);
      return 1;
    }
  }
  return 0;
}

static int fat_find_in_dir(fat16_esp_vol_t *v,
                           uint16_t dir_cluster,
                           const char *name,
                           fat_dir_loc_t *loc_out) {
  struct dir_find_ctx c;
  memset(&c, 0, sizeof(c));
  c.target = name;
  if (fat_walk_dir_sectors(v, dir_cluster, 0, dir_find_visit, &c) < 0) {
    return -1;
  }
  if (!c.found) return -1;
  if (loc_out) *loc_out = c.loc;
  return 0;
}

/* Check if a short11 name already exists in dir_cluster. */
struct short_check_ctx {
  const char *short11;
  int collision;
};

static int short_check_visit(fat16_esp_vol_t *v,
                             uint32_t sec_lba,
                             uint8_t sec[512],
                             void *arg) {
  (void)v;
  (void)sec_lba;
  struct short_check_ctx *c = (struct short_check_ctx *)arg;
  for (uint32_t off = 0; off < 512u; off += 32u) {
    const uint8_t *e = sec + off;
    if (e[0] == 0x00u) return 1;
    if (e[0] == 0xE5u || e[11] == FAT_ATTR_LFN || (e[11] & 0x08u)) continue;
    if (memcmp(e, c->short11, 11) == 0) {
      c->collision = 1;
      return 1;
    }
  }
  return 0;
}

struct slot_alloc_ctx {
  int needed;
  int run_len;
  uint32_t lbas[24];
  uint32_t offs[24];
  int found;
};

static int slot_alloc_visit(fat16_esp_vol_t *v,
                            uint32_t sec_lba,
                            uint8_t sec[512],
                            void *arg) {
  (void)v;
  struct slot_alloc_ctx *c = (struct slot_alloc_ctx *)arg;
  for (uint32_t off = 0; off < 512u; off += 32u) {
    const uint8_t *e = sec + off;
    if (e[0] == 0x00u || e[0] == 0xE5u) {
      c->lbas[c->run_len] = sec_lba;
      c->offs[c->run_len] = off;
      c->run_len++;
      if (c->run_len == c->needed) {
        c->found = 1;
        return 1;
      }
    } else {
      c->run_len = 0;
    }
  }
  return 0;
}

static int fat_write_dir_slots(fat16_esp_vol_t *v,
                               uint16_t dir_cluster,
                               const uint8_t *entries_raw,
                               int count) {
  struct slot_alloc_ctx sc;
  memset(&sc, 0, sizeof(sc));
  sc.needed = count;
  if (fat_walk_dir_sectors(v, dir_cluster, 1, slot_alloc_visit, &sc) < 0) {
    return -1;
  }
  if (!sc.found) return -1;

  for (int i = 0; i < count; i++) {
    uint8_t sec[512];
    if (fat_rd_sec(v, sc.lbas[i], sec, 1u) != 0) return -1;
    memcpy(sec + sc.offs[i], entries_raw + (size_t)i * 32u, 32u);
    if (fat_wr_sec(v, sc.lbas[i], sec, 1u) != 0) return -1;
  }
  return 0;
}

static int fat_insert_entry(fat16_esp_vol_t *v,
                            uint16_t dir_cluster,
                            const char *name,
                            uint8_t attr,
                            uint16_t start_cluster,
                            uint32_t file_size) {
  char short11[11];
  int need_lfn = !fat_is_exact_83(name, short11);
  if (need_lfn) {
    int suffix = 1;
    for (; suffix < 1000; suffix++) {
      fat_make_short_alias(name, suffix, short11);
      struct short_check_ctx chk;
      chk.short11 = short11;
      chk.collision = 0;
      (void)fat_walk_dir_sectors(v, dir_cluster, 0, short_check_visit, &chk);
      if (!chk.collision) break;
    }
  }

  size_t nlen = strlen(name);
  if (nlen == 0 || nlen > 255) return -1;
  int lfn_count = need_lfn ? (int)((nlen + 12u) / 13u) : 0;
  int total_slots = lfn_count + 1;
  if (total_slots > 24) return -1;

  uint8_t raw_slots[24 * 32];
  memset(raw_slots, 0, sizeof(raw_slots));

  uint8_t csum = fat_lfn_checksum((const uint8_t *)short11);
  for (int k = 0; k < lfn_count; k++) {
    int ord = lfn_count - k; /* written in reverse order on disk */
    uint8_t *lfn = raw_slots + (size_t)k * 32u;
    lfn[0] = (uint8_t)(ord | ((k == 0) ? 0x40u : 0x00u));
    lfn[11] = FAT_ATTR_LFN;
    lfn[12] = 0;
    lfn[13] = csum;
    lfn[26] = 0;
    lfn[27] = 0;
    static const uint8_t offs[13] = {
      1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30
    };
    size_t base = (size_t)(ord - 1) * 13u;
    for (int i = 0; i < 13; i++) {
      size_t idx = base + (size_t)i;
      uint16_t u;
      if (idx < nlen) {
        u = (uint8_t)name[idx];
      } else if (idx == nlen) {
        u = 0x0000u;
      } else {
        u = 0xFFFFu;
      }
      wr16(lfn + offs[i], u);
    }
  }

  uint8_t *sf = raw_slots + (size_t)lfn_count * 32u;
  memcpy(sf, short11, 11);
  sf[11] = attr;
  uint16_t dt_time = 0, dt_date = 0;
  fat_encode_dos_datetime(&dt_time, &dt_date);
  wr16(sf + 14, dt_time);
  wr16(sf + 16, dt_date);
  wr16(sf + 18, dt_date);
  wr16(sf + 22, dt_time);
  wr16(sf + 24, dt_date);
  wr16(sf + 26, start_cluster);
  wr32(sf + 28, file_size);

  return fat_write_dir_slots(v, dir_cluster, raw_slots, total_slots);
}

static int fat_resolve_parent_dir(fat16_esp_vol_t *v,
                                  const char *path,
                                  uint16_t *parent_cluster_out,
                                  const char **leaf_out) {
  if (!v || !path || path[0] != '/') return -1;
  const char *p = path;
  while (*p == '/') p++;
  if (!*p) return -1;

  uint16_t cur = 0;
  for (;;) {
    const char *slash = strchr(p, '/');
    if (!slash) {
      *parent_cluster_out = cur;
      *leaf_out = p;
      return (*p != '\0') ? 0 : -1;
    }
    size_t len = (size_t)(slash - p);
    if (len == 0 || len > 255) return -1;
    char comp[256];
    memcpy(comp, p, len);
    comp[len] = '\0';
    fat_dir_loc_t loc;
    if (fat_find_in_dir(v, cur, comp, &loc) != 0) return -1;
    if (!(loc.raw[11] & FAT_ATTR_DIRECTORY)) return -1;
    cur = rd16(loc.raw + 26);
    p = slash + 1;
    while (*p == '/') p++;
    if (!*p) return -1;
  }
}

int fat16_esp_format(const fs_part_io_t *io,
                     const char *label,
                     fat16_esp_vol_t *vol,
                     char *err_buf,
                     size_t err_sz) {
  if (!io || !io->read || !io->write || io->nsectors < 16384ULL) {
    set_err(err_buf, err_sz, "FAT16 ESP partition too small or invalid I/O");
    return -1;
  }
  if (io->nsectors > 0xFFFFFFFFULL) {
    set_err(err_buf, err_sz, "FAT16 ESP partition exceeds 32-bit sector count");
    return -1;
  }

  uint32_t total = (uint32_t)io->nsectors;
  uint16_t rsvd = 8u;
  uint8_t nfats = 2u;
  uint16_t root_ent = 512u;
  uint32_t root_secs = ((uint32_t)root_ent * 32u) / 512u;

  uint8_t spc = 0;
  uint16_t spf = 0;
  uint32_t clusters = 0;
  static const uint8_t spc_cands[7] = {1, 2, 4, 8, 16, 32, 64};
  for (size_t i = 0; i < 7; i++) {
    uint8_t c_spc = spc_cands[i];
    uint16_t c_spf = 1u;
    uint32_t c_clusters = 0;
    for (int iter = 0; iter < 5; iter++) {
      uint32_t overhead = (uint32_t)rsvd + (uint32_t)nfats * c_spf + root_secs;
      if (total <= overhead) {
        c_clusters = 0;
        break;
      }
      uint32_t data_secs = total - overhead;
      c_clusters = data_secs / c_spc;
      uint32_t fat_bytes = (c_clusters + 2u) * 2u;
      uint16_t new_spf = (uint16_t)((fat_bytes + 511u) / 512u);
      if (new_spf == c_spf) break;
      c_spf = new_spf;
    }
    if (c_clusters >= 4085u && c_clusters < 65525u) {
      spc = c_spc;
      spf = c_spf;
      clusters = c_clusters;
      break;
    }
  }

  if (spc == 0 || spf == 0) {
    set_err(err_buf, err_sz, "Cannot compute valid FAT16 cluster geometry");
    return -1;
  }

  fat16_esp_vol_t v;
  memset(&v, 0, sizeof(v));
  v.io = *io;
  v.bps = 512u;
  v.spc = spc;
  v.rsvd = rsvd;
  v.nfats = nfats;
  v.root_ent = root_ent;
  v.spf = spf;
  v.total_sectors = total;
  v.root_lba = (uint32_t)rsvd + (uint32_t)nfats * (uint32_t)spf;
  v.root_secs = root_secs;
  v.data_lba = v.root_lba + v.root_secs;
  v.total_clusters = clusters;
  v.next_free_cluster = 2u;

  /* Zero reserved + FATs + root directory in 64-sector (32 KiB) batches */
  uint8_t *zero_buf = (uint8_t *)calloc(64u, 512u);
  if (!zero_buf) {
    set_err(err_buf, err_sz, "Out of memory zeroing FAT16 metadata");
    return -1;
  }
  uint32_t meta_secs = v.data_lba;
  uint32_t s = 0;
  while (s < meta_secs) {
    uint32_t chunk = (meta_secs - s > 64u) ? 64u : (meta_secs - s);
    if (fat_wr_sec(&v, s, zero_buf, chunk) != 0) {
      free(zero_buf);
      set_err(err_buf, err_sz, "I/O error zeroing FAT16 metadata");
      return -1;
    }
    s += chunk;
  }
  free(zero_buf);

  /* Build BPB boot sector */
  uint8_t bpb[512];
  memset(bpb, 0, sizeof(bpb));
  bpb[0] = 0xEB;
  bpb[1] = 0x3C;
  bpb[2] = 0x90;
  memcpy(bpb + 3, "MSWIN4.1", 8);
  wr16(bpb + 11, 512u);
  bpb[13] = spc;
  wr16(bpb + 14, rsvd);
  bpb[16] = nfats;
  wr16(bpb + 17, root_ent);
  wr16(bpb + 19, (total <= 0xFFFFu) ? (uint16_t)total : 0u);
  bpb[21] = 0xF8u;
  wr16(bpb + 22, spf);
  wr16(bpb + 24, 63u);
  wr16(bpb + 26, 255u);
  wr32(bpb + 28, 0u);
  wr32(bpb + 32, (total > 0xFFFFu) ? total : 0u);
  bpb[36] = 0x80u;
  bpb[37] = 0x00u;
  bpb[38] = 0x29u;
  wr32(bpb + 39, (uint32_t)time(NULL) ^ 0x484F4231u);
  char lbl11[11];
  memset(lbl11, ' ', 11);
  if (label) {
    for (size_t i = 0; i < 11 && label[i]; i++) {
      lbl11[i] = (char)toupper((unsigned char)label[i]);
    }
  } else {
    memcpy(lbl11, "HOBBYBOOT  ", 11);
  }
  memcpy(bpb + 43, lbl11, 11);
  memcpy(bpb + 54, "FAT16   ", 8);
  bpb[510] = 0x55u;
  bpb[511] = 0xAAu;

  if (fat_wr_sec(&v, 0u, bpb, 1u) != 0) {
    set_err(err_buf, err_sz, "Failed writing FAT16 BPB");
    return -1;
  }

  /* Initialize FAT[0] and FAT[1] in both FAT1 and FAT2 */
  if (fat_set_entry(&v, 0u, 0xFFF8u) != 0 ||
      fat_set_entry(&v, 1u, 0xFFFFu) != 0) {
    set_err(err_buf, err_sz, "Failed initializing FAT16 tables");
    return -1;
  }

  /* Write matching volume label directory entry in root dir (required by fsck.fat). */
  uint8_t rsec[512];
  memset(rsec, 0, sizeof(rsec));
  memcpy(rsec, lbl11, 11);
  rsec[11] = 0x08u; /* Volume ID attribute */
  uint16_t dt_t = 0, dt_d = 0;
  fat_encode_dos_datetime(&dt_t, &dt_d);
  wr16(rsec + 14, dt_t);
  wr16(rsec + 16, dt_d);
  wr16(rsec + 22, dt_t);
  wr16(rsec + 24, dt_d);
  if (fat_wr_sec(&v, v.root_lba, rsec, 1u) != 0) {
    set_err(err_buf, err_sz, "Failed writing FAT16 volume label entry");
    return -1;
  }

  if (vol) *vol = v;
  return 0;
}

int fat16_esp_open(const fs_part_io_t *io,
                   fat16_esp_vol_t *vol,
                   char *err_buf,
                   size_t err_sz) {
  if (!io || !io->read || !vol || io->nsectors < 4u) {
    set_err(err_buf, err_sz, "Invalid FAT16 open arguments");
    return -1;
  }
  uint8_t bpb[512];
  if (io->read(io->ctx, 0u, bpb, 1u) != 0) {
    set_err(err_buf, err_sz, "Failed reading FAT16 BPB");
    return -1;
  }
  if (bpb[510] != 0x55u || bpb[511] != 0xAAu || rd16(bpb + 11) != 512u) {
    set_err(err_buf, err_sz, "Not a valid 512B FAT16 BPB");
    return -1;
  }
  memset(vol, 0, sizeof(*vol));
  vol->io = *io;
  vol->bps = 512u;
  vol->spc = bpb[13];
  vol->rsvd = rd16(bpb + 14);
  vol->nfats = bpb[16];
  vol->root_ent = rd16(bpb + 17);
  vol->spf = rd16(bpb + 22);
  uint32_t ts16 = rd16(bpb + 19);
  uint32_t ts32 = rd32(bpb + 32);
  vol->total_sectors = ts16 ? ts16 : ts32;
  if (vol->spc == 0 || vol->rsvd == 0 || vol->nfats == 0 ||
      vol->root_ent == 0 || vol->spf == 0 ||
      vol->total_sectors > io->nsectors) {
    set_err(err_buf, err_sz, "Corrupt FAT16 BPB geometry");
    return -1;
  }
  vol->root_lba = (uint32_t)vol->rsvd + (uint32_t)vol->nfats * (uint32_t)vol->spf;
  vol->root_secs = ((uint32_t)vol->root_ent * 32u + 511u) / 512u;
  vol->data_lba = vol->root_lba + vol->root_secs;
  if (vol->total_sectors <= vol->data_lba) {
    set_err(err_buf, err_sz, "FAT16 volume has no data area");
    return -1;
  }
  vol->total_clusters = (vol->total_sectors - vol->data_lba) / vol->spc;
  vol->next_free_cluster = 2u;
  return 0;
}

int fat16_esp_mkdir(fat16_esp_vol_t *vol, const char *path) {
  uint16_t parent_cl = 0;
  const char *leaf = NULL;
  if (fat_resolve_parent_dir(vol, path, &parent_cl, &leaf) != 0) return -1;

  fat_dir_loc_t existing;
  if (fat_find_in_dir(vol, parent_cl, leaf, &existing) == 0) {
    return (existing.raw[11] & FAT_ATTR_DIRECTORY) ? 0 : -1;
  }

  uint16_t cl = 0;
  if (fat_alloc_cluster(vol, &cl) != 0) return -1;
  if (fat_zero_cluster(vol, cl) != 0) return -1;

  /* Write '.' and '..' entries in first sector of new directory cluster */
  uint8_t sec[512];
  memset(sec, 0, sizeof(sec));
  uint16_t dt_t = 0, dt_d = 0;
  fat_encode_dos_datetime(&dt_t, &dt_d);

  memset(sec, ' ', 11);
  sec[0] = '.';
  sec[11] = FAT_ATTR_DIRECTORY;
  wr16(sec + 14, dt_t);
  wr16(sec + 16, dt_d);
  wr16(sec + 18, dt_d);
  wr16(sec + 22, dt_t);
  wr16(sec + 24, dt_d);
  wr16(sec + 26, cl);

  memset(sec + 32, ' ', 11);
  sec[32] = '.';
  sec[33] = '.';
  sec[32 + 11] = FAT_ATTR_DIRECTORY;
  wr16(sec + 32 + 14, dt_t);
  wr16(sec + 32 + 16, dt_d);
  wr16(sec + 32 + 18, dt_d);
  wr16(sec + 32 + 22, dt_t);
  wr16(sec + 32 + 24, dt_d);
  wr16(sec + 32 + 26, parent_cl);

  if (fat_wr_sec(vol, cluster_to_lba(vol, cl), sec, 1u) != 0) return -1;

  return fat_insert_entry(vol, parent_cl, leaf, FAT_ATTR_DIRECTORY, cl, 0u);
}

int fat16_esp_write_file(fat16_esp_vol_t *vol,
                         const char *path,
                         const void *data,
                         size_t len) {
  if (len > 0xFFFFFFFFu) return -1;
  uint16_t parent_cl = 0;
  const char *leaf = NULL;
  if (fat_resolve_parent_dir(vol, path, &parent_cl, &leaf) != 0) return -1;

  fat_dir_loc_t existing;
  int has_existing = (fat_find_in_dir(vol, parent_cl, leaf, &existing) == 0);
  if (has_existing && (existing.raw[11] & FAT_ATTR_DIRECTORY)) {
    return -1;
  }

  uint16_t start_cl = 0;
  if (len > 0) {
    uint32_t cl_bytes = (uint32_t)vol->spc * 512u;
    uint32_t nclusters = (uint32_t)((len + cl_bytes - 1u) / cl_bytes);
    uint16_t prev_cl = 0;
    const uint8_t *src = (const uint8_t *)data;
    size_t rem = len;
    uint8_t sec[512];

    for (uint32_t c = 0; c < nclusters; c++) {
      uint16_t cl = 0;
      if (fat_alloc_cluster(vol, &cl) != 0) {
        if (start_cl) fat_free_chain(vol, start_cl);
        return -1;
      }
      if (c == 0) {
        start_cl = cl;
      } else {
        if (fat_set_entry(vol, prev_cl, cl) != 0) {
          fat_free_chain(vol, start_cl);
          return -1;
        }
      }
      prev_cl = cl;

      uint32_t base_lba = cluster_to_lba(vol, cl);
      if (rem >= cl_bytes) {
        if (fat_wr_sec(vol, base_lba, src, vol->spc) != 0) {
          fat_free_chain(vol, start_cl);
          return -1;
        }
        src += cl_bytes;
        rem -= cl_bytes;
      } else {
        for (uint8_t s = 0; s < vol->spc; s++) {
          size_t chunk = rem < 512u ? rem : 512u;
          if (chunk == 512u) {
            if (fat_wr_sec(vol, base_lba + s, src, 1u) != 0) {
              fat_free_chain(vol, start_cl);
              return -1;
            }
          } else {
            memset(sec, 0, sizeof(sec));
            if (chunk > 0) memcpy(sec, src, chunk);
            if (fat_wr_sec(vol, base_lba + s, sec, 1u) != 0) {
              fat_free_chain(vol, start_cl);
              return -1;
            }
          }
          src += chunk;
          rem -= chunk;
        }
      }
    }
  }

  if (has_existing) {
    uint16_t old_cl = rd16(existing.raw + 26);
    if (old_cl >= 2u) fat_free_chain(vol, old_cl);
    uint8_t sec[512];
    if (fat_rd_sec(vol, existing.lba, sec, 1u) != 0) return -1;
    wr16(sec + existing.off + 26, start_cl);
    wr32(sec + existing.off + 28, (uint32_t)len);
    return fat_wr_sec(vol, existing.lba, sec, 1u);
  }

  return fat_insert_entry(vol, parent_cl, leaf, FAT_ATTR_ARCHIVE, start_cl,
                          (uint32_t)len);
}

int fat16_esp_exists(fat16_esp_vol_t *vol,
                     const char *path,
                     int *is_dir_out,
                     uint32_t *size_out) {
  uint16_t parent_cl = 0;
  const char *leaf = NULL;
  if (fat_resolve_parent_dir(vol, path, &parent_cl, &leaf) != 0) return -1;
  fat_dir_loc_t loc;
  if (fat_find_in_dir(vol, parent_cl, leaf, &loc) != 0) return -1;
  if (is_dir_out) *is_dir_out = (loc.raw[11] & FAT_ATTR_DIRECTORY) ? 1 : 0;
  if (size_out) *size_out = rd32(loc.raw + 28);
  return 0;
}

/* ======================================================================== */
/* 2. Pure-C ext4 Root formatter (4 KiB blocks, 256B inodes, CRC32C)        */
/* ======================================================================== */

#define EXT4_BS       4096u
#define EXT4_SPB      8u
#define EXT4_BPG      32768u
#define EXT4_INODE_SZ 256u
#define EXT4_DESC_SZ  64u
#define EXT4_FLEX_LOG 4u
#define EXT4_FLEX_GRP (1u << EXT4_FLEX_LOG)

static int ext4_wr_blk(const fs_part_io_t *io, uint64_t blk, const void *buf) {
  uint64_t sec = blk * EXT4_SPB;
  if (sec + EXT4_SPB > io->nsectors) return -1;
  return io->write(io->ctx, sec, buf, EXT4_SPB);
}

static int ext4_wr_blks(const fs_part_io_t *io, uint64_t blk, const void *buf, uint32_t nblks) {
  uint64_t sec = blk * EXT4_SPB;
  uint64_t nsec = (uint64_t)nblks * EXT4_SPB;
  if (sec > io->nsectors || nsec > io->nsectors - sec) return -1;
  return io->write(io->ctx, sec, buf, (uint32_t)nsec);
}

static int is_pow_of(uint32_t v, uint32_t b) {
  if (v == 0) return 0;
  while (v > 1) {
    if ((v % b) != 0) return 0;
    v /= b;
  }
  return 1;
}

static int ext4_bg_has_super(uint32_t g) {
  if (g == 0 || g == 1) return 1;
  return is_pow_of(g, 3u) || is_pow_of(g, 5u) || is_pow_of(g, 7u);
}

static void make_uuid(uint8_t out[16], const uint8_t opt[16], uint64_t seed_val) {
  if (opt) {
    int nz = 0;
    for (int i = 0; i < 16; i++) {
      if (opt[i] != 0) nz = 1;
    }
    if (nz) {
      memcpy(out, opt, 16);
      return;
    }
  }
  uint64_t s = (uint64_t)time(NULL) * 0x9E3779B97F4A7C15ULL ^ seed_val;
  for (int i = 0; i < 16; i++) {
    s ^= s >> 12;
    s ^= s << 25;
    s ^= s >> 27;
    out[i] = (uint8_t)((s * 0x2545F4914F6CDD1DULL) >> 56);
  }
  out[6] = (uint8_t)((out[6] & 0x0Fu) | 0x40u);
  out[8] = (uint8_t)((out[8] & 0x3Fu) | 0x80u);
}

static uint16_t ext4_calc_gdt_csum(uint32_t csum_seed, uint32_t g, const uint8_t *gd) {
  uint8_t gle[4];
  uint8_t zero2[2] = {0, 0};
  wr32(gle, g);
  uint32_t crc = ext4_crc32c(csum_seed, gle, 4);
  crc = ext4_crc32c(crc, gd, 0x1Eu);
  crc = ext4_crc32c(crc, zero2, 2);
  crc = ext4_crc32c(crc, gd + 0x20u, EXT4_DESC_SZ - 0x20u);
  return (uint16_t)(crc & 0xFFFFu);
}

static uint32_t ext4_calc_inode_csum(uint32_t csum_seed, uint32_t ino, const uint8_t *raw) {
  uint8_t le_ino[4], le_gen[4];
  uint8_t zero2[2] = {0, 0};
  wr32(le_ino, ino);
  wr32(le_gen, rd32(raw + 0x64u));
  uint32_t crc = ext4_crc32c(csum_seed, le_ino, 4);
  crc = ext4_crc32c(crc, le_gen, 4);
  crc = ext4_crc32c(crc, raw, 0x7Cu);
  crc = ext4_crc32c(crc, zero2, 2);
  crc = ext4_crc32c(crc, raw + 0x7Eu, 2);
  crc = ext4_crc32c(crc, raw + 0x80u, 2);
  crc = ext4_crc32c(crc, zero2, 2);
  crc = ext4_crc32c(crc, raw + 0x84u, EXT4_INODE_SZ - 0x84u);
  return crc;
}

static uint32_t ext4_calc_dir_csum(uint32_t csum_seed, uint32_t ino, uint32_t gen,
                                   const uint8_t *blk) {
  uint8_t le_ino[4], le_gen[4];
  wr32(le_ino, ino);
  wr32(le_gen, gen);
  uint32_t crc = ext4_crc32c(csum_seed, le_ino, 4);
  crc = ext4_crc32c(crc, le_gen, 4);
  return ext4_crc32c(crc, blk, EXT4_BS - 12u);
}

struct ext4_grp_meta {
  uint64_t bbitmap;
  uint64_t ibitmap;
  uint64_t itable;
  uint32_t free_b;
  uint32_t free_i;
  uint32_t dirs;
  uint32_t bbm_csum;
  uint32_t ibm_csum;
};

static void bm_set(uint8_t *bm, uint32_t bit) {
  bm[bit >> 3] |= (uint8_t)(1u << (bit & 7u));
}

static void ext4_build_dir_inode(uint8_t raw[EXT4_INODE_SZ],
                                 uint32_t csum_seed,
                                 uint32_t ino,
                                 uint16_t mode,
                                 uint16_t links,
                                 uint32_t now_ts,
                                 uint64_t data_blk) {
  memset(raw, 0, EXT4_INODE_SZ);
  wr16(raw + 0x00u, mode);
  wr16(raw + 0x02u, 0u);
  wr32(raw + 0x04u, EXT4_BS);
  wr32(raw + 0x08u, now_ts);
  wr32(raw + 0x0Cu, now_ts);
  wr32(raw + 0x10u, now_ts);
  wr32(raw + 0x14u, 0u);
  wr16(raw + 0x18u, 0u);
  wr16(raw + 0x1Au, links);
  wr32(raw + 0x1Cu, EXT4_SPB); /* 8 sectors of 512B */
  wr32(raw + 0x20u, EXT4_EXTENTS_FL);

  /* Extent header + 1 leaf extent at 0x28 */
  uint8_t *eh = raw + 0x28u;
  wr16(eh + 0, EXT4_EXT_MAGIC);
  wr16(eh + 2, 1u); /* eh_entries */
  wr16(eh + 4, 4u); /* eh_max */
  wr16(eh + 6, 0u); /* eh_depth */
  wr32(eh + 8, 0u);
  uint8_t *ee = eh + 12u;
  wr32(ee + 0, 0u);                                    /* ee_block */
  wr16(ee + 4, 1u);                                    /* ee_len */
  wr16(ee + 6, (uint16_t)(data_blk >> 32));            /* ee_start_hi */
  wr32(ee + 8, (uint32_t)(data_blk & 0xFFFFFFFFu));    /* ee_start_lo */

  wr32(raw + 0x64u, 0u);                               /* i_generation */
  wr16(raw + 0x80u, 32u);                              /* i_extra_isize */
  wr32(raw + 0x90u, now_ts);                           /* i_crtime */

  uint32_t csum = ext4_calc_inode_csum(csum_seed, ino, raw);
  wr16(raw + 0x7Cu, (uint16_t)(csum & 0xFFFFu));
  wr16(raw + 0x82u, (uint16_t)(csum >> 16));
}

int ext4_format_root(const fs_part_io_t *io,
                     const char *label,
                     const uint8_t uuid_opt[16],
                     char *err_buf,
                     size_t err_sz) {
  if (!io || !io->write || io->nsectors < 16384ULL) {
    set_err(err_buf, err_sz, "ext4 partition too small (minimum 8 MiB)");
    return -1;
  }

  uint64_t blocks_count = io->nsectors / EXT4_SPB;
  uint32_t groups = (uint32_t)((blocks_count + EXT4_BPG - 1ULL) / EXT4_BPG);
  if (groups == 0) {
    set_err(err_buf, err_sz, "ext4 block count too small");
    return -1;
  }

  /* Choose inodes per group (multiple of 16 for 256B inodes in 4KiB blocks). */
  uint32_t ipg;
  if (blocks_count < EXT4_BPG) {
    ipg = (uint32_t)((blocks_count / 4ULL) & ~15ULL);
    if (ipg < 128u) ipg = 128u;
    if (ipg > 8192u) ipg = 8192u;
  } else {
    ipg = 8192u;
  }
  uint32_t itb_per_group = (ipg * EXT4_INODE_SZ) / EXT4_BS;
  uint32_t gdt_blocks = (uint32_t)(((uint64_t)groups * EXT4_DESC_SZ + EXT4_BS - 1ULL) / EXT4_BS);

  /* Avoid an unpopulated tiny trailing stub at a flex_bg boundary. */
  if (groups > 1u && (groups % EXT4_FLEX_GRP) == 1u) {
    uint32_t last_g = groups - 1u;
    uint64_t last_n = blocks_count - (uint64_t)last_g * EXT4_BPG;
    uint64_t need = (ext4_bg_has_super(last_g) ? (1ULL + gdt_blocks) : 0ULL) +
                    2ULL + itb_per_group + 16ULL;
    if (last_n < need) {
      blocks_count = (uint64_t)last_g * EXT4_BPG;
      groups = last_g;
      gdt_blocks = (uint32_t)(((uint64_t)groups * EXT4_DESC_SZ + EXT4_BS - 1ULL) / EXT4_BS);
    }
  }

  uint64_t inodes_count64 = (uint64_t)groups * (uint64_t)ipg;
  if (inodes_count64 > 0xFFFFFFFFULL) {
    set_err(err_buf, err_sz, "ext4 inode count overflows 32-bit");
    return -1;
  }
  uint32_t inodes_count = (uint32_t)inodes_count64;

  struct ext4_grp_meta *gmeta =
      (struct ext4_grp_meta *)calloc(groups, sizeof(struct ext4_grp_meta));
  uint8_t *gdt_buf = (uint8_t *)calloc(gdt_blocks, EXT4_BS);
  uint8_t *blk = (uint8_t *)malloc(EXT4_BS);
  if (!gmeta || !gdt_buf || !blk) {
    free(gmeta);
    free(gdt_buf);
    free(blk);
    set_err(err_buf, err_sz, "Out of memory during ext4 format");
    return -1;
  }

  /* Place metadata per flex_bg (16 groups) inside each flex_bg's first group. */
  for (uint32_t f0 = 0; f0 < groups; f0 += EXT4_FLEX_GRP) {
    uint32_t f1 = (f0 + EXT4_FLEX_GRP < groups) ? (f0 + EXT4_FLEX_GRP) : groups;
    uint64_t cur = (uint64_t)f0 * EXT4_BPG;
    if (ext4_bg_has_super(f0)) {
      cur += 1ULL + gdt_blocks;
    }
    for (uint32_t g = f0; g < f1; g++) {
      gmeta[g].bbitmap = cur++;
    }
    for (uint32_t g = f0; g < f1; g++) {
      gmeta[g].ibitmap = cur++;
    }
    for (uint32_t g = f0; g < f1; g++) {
      gmeta[g].itable = cur;
      cur += itb_per_group;
    }
    uint64_t f0_end = (uint64_t)f0 * EXT4_BPG +
                      ((blocks_count - (uint64_t)f0 * EXT4_BPG < EXT4_BPG)
                           ? (blocks_count - (uint64_t)f0 * EXT4_BPG)
                           : EXT4_BPG);
    if (cur + 4ULL > f0_end) {
      free(gmeta);
      free(gdt_buf);
      free(blk);
      set_err(err_buf, err_sz, "Insufficient space in flex_bg for ext4 metadata");
      return -1;
    }
  }

  /* Data blocks for root '/' (inode 2) and '/lost+found' (inode 11) in group 0. */
  uint32_t last_f0_g = (groups < EXT4_FLEX_GRP) ? (groups - 1u) : (EXT4_FLEX_GRP - 1u);
  uint64_t meta0_end = gmeta[last_f0_g].itable + itb_per_group;
  uint64_t root_data_blk = meta0_end;
  uint64_t lf_data_blk = meta0_end + 1ULL;

  uint8_t uuid[16];
  make_uuid(uuid, uuid_opt, blocks_count);
  uint32_t csum_seed = ext4_crc32c(~0u, uuid, 16u);
  uint32_t now_ts = (uint32_t)time(NULL);
  if (now_ts == 0) now_ts = 1763000000u;

  /* 1. Zero all inode tables across all groups in 64-block (256 KiB) batches. */
  uint32_t zero_batch = 64u;
  uint8_t *zero_big = (uint8_t *)calloc(zero_batch, EXT4_BS);
  if (!zero_big) {
    free(gmeta); free(gdt_buf); free(blk);
    set_err(err_buf, err_sz, "Out of memory zeroing ext4 inode tables");
    return -1;
  }
  for (uint32_t g = 0; g < groups; g++) {
    uint32_t t = 0;
    while (t < itb_per_group) {
      uint32_t chunk = (itb_per_group - t > zero_batch) ? zero_batch : (itb_per_group - t);
      if (ext4_wr_blks(io, gmeta[g].itable + t, zero_big, chunk) != 0) {
        free(zero_big); free(gmeta); free(gdt_buf); free(blk);
        set_err(err_buf, err_sz, "I/O error zeroing ext4 inode table");
        return -1;
      }
      t += chunk;
    }
  }
  free(zero_big);

  /* 2. Build and write root (ino 2) and lost+found (ino 11) in group 0's itable block 0. */
  memset(blk, 0, EXT4_BS);
  ext4_build_dir_inode(blk + 1u * EXT4_INODE_SZ, csum_seed, 2u,
                       EXT2_S_IFDIR | 0755u, 3u, now_ts, root_data_blk);
  ext4_build_dir_inode(blk + 10u * EXT4_INODE_SZ, csum_seed, 11u,
                       EXT2_S_IFDIR | 0700u, 2u, now_ts, lf_data_blk);
  if (ext4_wr_blk(io, gmeta[0].itable, blk) != 0) {
    free(gmeta); free(gdt_buf); free(blk);
    set_err(err_buf, err_sz, "I/O error writing root/lost+found inodes");
    return -1;
  }

  /* 3. Write root directory data block (root_data_blk) with tail CRC32C. */
  memset(blk, 0, EXT4_BS);
  /* "." -> ino 2, rec_len 12 */
  wr32(blk + 0, 2u); wr16(blk + 4, 12u); blk[6] = 1u; blk[7] = EXT2_FT_DIR; blk[8] = '.';
  /* ".." -> ino 2, rec_len 12 */
  wr32(blk + 12, 2u); wr16(blk + 16, 12u); blk[18] = 2u; blk[19] = EXT2_FT_DIR;
  blk[20] = '.'; blk[21] = '.';
  /* "lost+found" -> ino 11, rec_len 4084 - 24 = 4060 */
  wr32(blk + 24, 11u); wr16(blk + 28, (uint16_t)(EXT4_BS - 12u - 24u));
  blk[30] = 10u; blk[31] = EXT2_FT_DIR; memcpy(blk + 32, "lost+found", 10);
  /* ext4_dir_entry_tail at 4084 */
  uint8_t *tail = blk + EXT4_BS - 12u;
  wr32(tail + 0, 0u); wr16(tail + 4, 12u); tail[6] = 0u; tail[7] = EXT4_FT_DIR_CSUM;
  wr32(tail + 8, ext4_calc_dir_csum(csum_seed, 2u, 0u, blk));
  if (ext4_wr_blk(io, root_data_blk, blk) != 0) {
    free(gmeta); free(gdt_buf); free(blk);
    set_err(err_buf, err_sz, "I/O error writing root directory block");
    return -1;
  }

  /* 4. Write lost+found directory data block (lf_data_blk) with tail CRC32C. */
  memset(blk, 0, EXT4_BS);
  wr32(blk + 0, 11u); wr16(blk + 4, 12u); blk[6] = 1u; blk[7] = EXT2_FT_DIR; blk[8] = '.';
  wr32(blk + 12, 2u); wr16(blk + 16, (uint16_t)(EXT4_BS - 12u - 12u));
  blk[18] = 2u; blk[19] = EXT2_FT_DIR; blk[20] = '.'; blk[21] = '.';
  tail = blk + EXT4_BS - 12u;
  wr32(tail + 0, 0u); wr16(tail + 4, 12u); tail[6] = 0u; tail[7] = EXT4_FT_DIR_CSUM;
  wr32(tail + 8, ext4_calc_dir_csum(csum_seed, 11u, 0u, blk));
  if (ext4_wr_blk(io, lf_data_blk, blk) != 0) {
    free(gmeta); free(gdt_buf); free(blk);
    set_err(err_buf, err_sz, "I/O error writing lost+found directory block");
    return -1;
  }

  /* 5. Build and write block bitmaps & inode bitmaps for every group. */
  uint64_t total_free_blocks = 0;
  uint32_t total_free_inodes = 0;

  for (uint32_t g = 0; g < groups; g++) {
    uint64_t g_start = (uint64_t)g * EXT4_BPG;
    uint64_t left = blocks_count - g_start;
    uint32_t nblks = (left < EXT4_BPG) ? (uint32_t)left : EXT4_BPG;

    /* Block bitmap */
    memset(blk, 0, EXT4_BS);
    if (ext4_bg_has_super(g)) {
      for (uint32_t i = 0; i < 1u + gdt_blocks && i < nblks; i++) {
        bm_set(blk, i);
      }
    }
    for (uint32_t h = 0; h < groups; h++) {
      if (gmeta[h].bbitmap >= g_start && gmeta[h].bbitmap < g_start + nblks) {
        bm_set(blk, (uint32_t)(gmeta[h].bbitmap - g_start));
      }
      if (gmeta[h].ibitmap >= g_start && gmeta[h].ibitmap < g_start + nblks) {
        bm_set(blk, (uint32_t)(gmeta[h].ibitmap - g_start));
      }
      for (uint32_t t = 0; t < itb_per_group; t++) {
        uint64_t tb = gmeta[h].itable + t;
        if (tb >= g_start && tb < g_start + nblks) {
          bm_set(blk, (uint32_t)(tb - g_start));
        }
      }
    }
    if (root_data_blk >= g_start && root_data_blk < g_start + nblks) {
      bm_set(blk, (uint32_t)(root_data_blk - g_start));
    }
    if (lf_data_blk >= g_start && lf_data_blk < g_start + nblks) {
      bm_set(blk, (uint32_t)(lf_data_blk - g_start));
    }
    uint32_t used_b = 0;
    for (uint32_t bit = 0; bit < nblks; bit++) {
      if ((blk[bit >> 3] >> (bit & 7u)) & 1u) used_b++;
    }
    for (uint32_t bit = nblks; bit < EXT4_BS * 8u; bit++) {
      bm_set(blk, bit);
    }
    gmeta[g].free_b = nblks - used_b;
    total_free_blocks += gmeta[g].free_b;
    gmeta[g].bbm_csum = ext4_crc32c(csum_seed, blk, EXT4_BPG / 8u);
    if (ext4_wr_blk(io, gmeta[g].bbitmap, blk) != 0) {
      free(gmeta); free(gdt_buf); free(blk);
      set_err(err_buf, err_sz, "I/O error writing ext4 block bitmap");
      return -1;
    }

    /* Inode bitmap */
    memset(blk, 0, EXT4_BS);
    uint32_t used_i = 0;
    if (g == 0) {
      /* Inodes 1..11 (reserved 1..10 including root 2 + lost+found 11) */
      for (uint32_t bit = 0; bit < 11u; bit++) {
        bm_set(blk, bit);
      }
      used_i = 11u;
      gmeta[g].dirs = 2u;
    } else {
      gmeta[g].dirs = 0u;
    }
    for (uint32_t bit = ipg; bit < EXT4_BS * 8u; bit++) {
      bm_set(blk, bit);
    }
    gmeta[g].free_i = ipg - used_i;
    total_free_inodes += gmeta[g].free_i;
    gmeta[g].ibm_csum = ext4_crc32c(csum_seed, blk, ipg / 8u);
    if (ext4_wr_blk(io, gmeta[g].ibitmap, blk) != 0) {
      free(gmeta); free(gdt_buf); free(blk);
      set_err(err_buf, err_sz, "I/O error writing ext4 inode bitmap");
      return -1;
    }

    /* Populate GDT entry `g` */
    uint8_t *gd = gdt_buf + (size_t)g * EXT4_DESC_SZ;
    wr32(gd + 0x00u, (uint32_t)(gmeta[g].bbitmap & 0xFFFFFFFFu));
    wr32(gd + 0x04u, (uint32_t)(gmeta[g].ibitmap & 0xFFFFFFFFu));
    wr32(gd + 0x08u, (uint32_t)(gmeta[g].itable & 0xFFFFFFFFu));
    wr16(gd + 0x0Cu, (uint16_t)(gmeta[g].free_b & 0xFFFFu));
    wr16(gd + 0x0Eu, (uint16_t)(gmeta[g].free_i & 0xFFFFu));
    wr16(gd + 0x10u, (uint16_t)(gmeta[g].dirs & 0xFFFFu));
    wr16(gd + 0x12u, EXT4_BG_INODE_ZEROED);
    wr16(gd + 0x18u, (uint16_t)(gmeta[g].bbm_csum & 0xFFFFu));
    wr16(gd + 0x1Au, (uint16_t)(gmeta[g].ibm_csum & 0xFFFFu));
    wr16(gd + 0x1Cu, 0u); /* bg_itable_unused */
    wr32(gd + 0x20u, (uint32_t)(gmeta[g].bbitmap >> 32));
    wr32(gd + 0x24u, (uint32_t)(gmeta[g].ibitmap >> 32));
    wr32(gd + 0x28u, (uint32_t)(gmeta[g].itable >> 32));
    wr16(gd + 0x2Cu, (uint16_t)(gmeta[g].free_b >> 16));
    wr16(gd + 0x2Eu, (uint16_t)(gmeta[g].free_i >> 16));
    wr16(gd + 0x30u, (uint16_t)(gmeta[g].dirs >> 16));
    wr16(gd + 0x38u, (uint16_t)(gmeta[g].bbm_csum >> 16));
    wr16(gd + 0x3Au, (uint16_t)(gmeta[g].ibm_csum >> 16));
    wr16(gd + 0x1Eu, ext4_calc_gdt_csum(csum_seed, g, gd));
  }

  /* 6. Build Superblock (1024 bytes) and write primary + sparse backups + GDTs. */
  uint8_t sb[1024];
  memset(sb, 0, sizeof(sb));
  wr32(sb + 0x00u, inodes_count);
  wr32(sb + 0x04u, (uint32_t)(blocks_count & 0xFFFFFFFFu));
  wr32(sb + 0x08u, 0u);
  wr32(sb + 0x0Cu, (uint32_t)(total_free_blocks & 0xFFFFFFFFu));
  wr32(sb + 0x10u, total_free_inodes);
  wr32(sb + 0x14u, 0u);  /* s_first_data_block */
  wr32(sb + 0x18u, 2u);  /* s_log_block_size -> 4096 */
  wr32(sb + 0x1Cu, 2u);  /* s_log_cluster_size */
  wr32(sb + 0x20u, EXT4_BPG);
  wr32(sb + 0x24u, EXT4_BPG);
  wr32(sb + 0x28u, ipg);
  wr32(sb + 0x2Cu, 0u);  /* s_mtime */
  wr32(sb + 0x30u, now_ts);
  wr16(sb + 0x34u, 0u);  /* s_mnt_count */
  wr16(sb + 0x36u, 0xFFFFu); /* s_max_mnt_count = -1 */
  wr16(sb + 0x38u, 0xEF53u);
  wr16(sb + 0x3Au, EXT2_VALID_FS);
  wr16(sb + 0x3Cu, 1u);  /* s_errors = continue */
  wr16(sb + 0x3Eu, 0u);
  wr32(sb + 0x40u, now_ts);
  wr32(sb + 0x44u, 0u);
  wr32(sb + 0x48u, 0u);  /* Linux */
  wr32(sb + 0x4Cu, 1u);  /* rev 1 */
  wr16(sb + 0x50u, 0u);
  wr16(sb + 0x52u, 0u);
  wr32(sb + 0x54u, 11u); /* s_first_ino */
  wr16(sb + 0x58u, EXT4_INODE_SZ);
  wr16(sb + 0x5Au, 0u);  /* s_block_group_nr */

  uint32_t feat_compat = 0u;
  uint32_t feat_incompat = EXT2_FEATURE_INCOMPAT_FILETYPE |
                           EXT4_FEATURE_INCOMPAT_EXTENTS |
                           EXT4_FEATURE_INCOMPAT_64BIT |
                           EXT4_FEATURE_INCOMPAT_FLEX_BG;
  uint32_t feat_ro = EXT2_FEATURE_RO_COMPAT_SPARSE_SUPER |
                     EXT2_FEATURE_RO_COMPAT_LARGE_FILE |
                     EXT4_FEATURE_RO_COMPAT_HUGE_FILE |
                     EXT4_FEATURE_RO_COMPAT_DIR_NLINK |
                     EXT4_FEATURE_RO_COMPAT_EXTRA_ISIZE |
                     EXT4_FEATURE_RO_COMPAT_METADATA_CSUM;
  wr32(sb + 0x5Cu, feat_compat);
  wr32(sb + 0x60u, feat_incompat);
  wr32(sb + 0x64u, feat_ro);
  memcpy(sb + 0x68u, uuid, 16u);
  const char *vol_name = label ? label : "HOBBYROOT";
  size_t vlen = strlen(vol_name);
  if (vlen > 15u) vlen = 15u;
  memcpy(sb + 0x78u, vol_name, vlen);

  wr16(sb + 0xFEu, EXT4_DESC_SZ);
  wr32(sb + 0x150u, (uint32_t)(blocks_count >> 32));
  wr32(sb + 0x154u, 0u);
  wr32(sb + 0x158u, (uint32_t)(total_free_blocks >> 32));
  wr16(sb + 0x15Cu, 32u); /* s_min_extra_isize */
  wr16(sb + 0x15Eu, 32u); /* s_want_extra_isize */
  sb[0x174u] = EXT4_FLEX_LOG;
  sb[0x175u] = 1u;        /* CRC32C */
  wr32(sb + 0x194u, now_ts);

  for (uint32_t g = 0; g < groups; g++) {
    if (!ext4_bg_has_super(g)) continue;
    uint64_t sb_blk = (uint64_t)g * EXT4_BPG;
    if (sb_blk + 1ULL + gdt_blocks > blocks_count) continue;

    wr16(sb + 0x5Au, (uint16_t)g);
    wr32(sb + 0x3FCu, ext4_crc32c(~0u, sb, 0x3FCu));

    memset(blk, 0, EXT4_BS);
    if (g == 0u) {
      memcpy(blk + 1024u, sb, 1024u);
    } else {
      memcpy(blk, sb, 1024u);
    }
    if (ext4_wr_blk(io, sb_blk, blk) != 0) {
      free(gmeta); free(gdt_buf); free(blk);
      set_err(err_buf, err_sz, "I/O error writing ext4 superblock");
      return -1;
    }
    for (uint32_t b = 0; b < gdt_blocks; b++) {
      if (ext4_wr_blk(io, sb_blk + 1ULL + b, gdt_buf + (size_t)b * EXT4_BS) != 0) {
        free(gmeta); free(gdt_buf); free(blk);
        set_err(err_buf, err_sz, "I/O error writing ext4 GDT");
        return -1;
      }
    }
  }

  free(gmeta);
  free(gdt_buf);
  free(blk);
  return 0;
}

/* ======================================================================== */
/* 3. Linux v1 SWAPSPACE2 formatter                                         */
/* ======================================================================== */

void swap_build_header_page(uint8_t page4k[4096], uint32_t total_pages) {
  memset(page4k, 0, 4096u);
  wr32(page4k + 1024u, 1u);
  wr32(page4k + 1028u, (total_pages > 0u) ? (total_pages - 1u) : 0u);
  wr32(page4k + 1032u, 0u);
  memcpy(page4k + 4086u, "SWAPSPACE2", 10u);
}

int swap_format_partition(const fs_part_io_t *io,
                          char *err_buf,
                          size_t err_sz) {
  if (!io || !io->write || io->nsectors < 16ULL) {
    set_err(err_buf, err_sz, "Swap partition too small (minimum 2 pages)");
    return -1;
  }
  uint64_t pages64 = io->nsectors / 8ULL;
  uint32_t pages = (pages64 > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : (uint32_t)pages64;
  uint8_t page[4096];
  swap_build_header_page(page, pages);
  if (io->write(io->ctx, 0ULL, page, 8u) != 0) {
    set_err(err_buf, err_sz, "I/O error writing SWAPSPACE2 header");
    return -1;
  }
  return 0;
}
