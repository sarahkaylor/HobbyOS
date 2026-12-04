#include "jbd2.h"
#include "crc32c.h"
#include "errno.h"

extern void *memcpy(void *dst, const void *src, size_t n);
extern void *memset(void *dst, int c, size_t n);

/* ======================================================================== */
/* Big-endian & little-endian byte helpers (ARM64 EL1 Device-memory safe)   */
/* ======================================================================== */

static inline uint16_t rd_be16(const uint8_t *p) {
  return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static inline uint32_t rd_be32(const uint8_t *p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
         ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static inline uint64_t rd_be64(const uint8_t *p) {
  return ((uint64_t)rd_be32(p) << 32) | (uint64_t)rd_be32(p + 4);
}

static inline void wr_be16(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)(v >> 8);
  p[1] = (uint8_t)v;
}

static inline void wr_be32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v >> 24);
  p[1] = (uint8_t)(v >> 16);
  p[2] = (uint8_t)(v >> 8);
  p[3] = (uint8_t)v;
}

static inline uint32_t rd_le32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
         ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void wr_le32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
  p[2] = (uint8_t)(v >> 16);
  p[3] = (uint8_t)(v >> 24);
}

static uint8_t *j_scratch(struct ext2_fs *fs, uint32_t idx) {
  if (idx >= EXT2_RUN_MAX || !fs->alloc_buf) return 0;
  while (fs->nscratch <= idx) {
    uint8_t *b = (uint8_t *)fs->alloc_buf(4096);
    if (!b) return 0;
    fs->scratch[fs->nscratch++] = b;
  }
  return fs->scratch[idx];
}

static uint32_t j_next(const struct jbd2_sb *jsb, uint32_t jblk) {
  jblk++;
  return (jblk >= jsb->maxlen) ? jsb->first : jblk;
}

static int j_read_lblk(struct ext2_fs *fs, uint32_t jlblk, void *buf) {
  uint64_t pblk = 0;
  int rc = ext2_bmap_blk(fs, EXT4_JOURNAL_INO, jlblk, &pblk);
  if (rc) return rc;
  if (!pblk) return -EIO;
  return ext2_dev_read_blk(fs, pblk, buf);
}

static int j_write_lblk(struct ext2_fs *fs, uint32_t jlblk, const void *buf) {
  uint64_t pblk = 0;
  int rc = ext2_bmap_blk(fs, EXT4_JOURNAL_INO, jlblk, &pblk);
  if (rc) return rc;
  if (!pblk) return -EIO;
  return ext2_dev_write_blk(fs, pblk, buf);
}

static uint32_t j_sb_csum(const uint8_t *raw) {
  uint8_t tmp[1024];
  memcpy(tmp, raw, 1024);
  tmp[0xFC] = tmp[0xFD] = tmp[0xFE] = tmp[0xFF] = 0;
  return ext4_crc32c(~0u, tmp, 1024);
}

static uint32_t j_block_tail_csum(uint32_t csum_seed, const uint8_t *blk,
                                  uint32_t bs) {
  uint32_t c = ext4_crc32c(csum_seed, blk, bs - 4u);
  static const uint8_t zero4[4] = {0, 0, 0, 0};
  return ext4_crc32c(c, zero4, 4);
}

static uint32_t j_commit_csum(uint32_t csum_seed, const uint8_t *blk,
                              uint32_t bs) {
  uint32_t c = ext4_crc32c(csum_seed, blk, 0x10u);
  static const uint8_t zero4[4] = {0, 0, 0, 0};
  c = ext4_crc32c(c, zero4, 4);
  if (bs > 0x14u) c = ext4_crc32c(c, blk + 0x14u, bs - 0x14u);
  return c;
}

static uint32_t j_tag_data_csum(uint32_t csum_seed, uint32_t seq,
                                const uint8_t *data, uint32_t bs) {
  uint8_t seq_be[4];
  wr_be32(seq_be, seq);
  uint32_t c = ext4_crc32c(csum_seed, seq_be, 4);
  return ext4_crc32c(c, data, bs);
}

/* ======================================================================== */
/* Superblock read & validation                                             */
/* ======================================================================== */

int jbd2_read_sb(struct ext2_fs *fs, struct jbd2_sb *out) {
  if (!fs || !out) return -EINVAL;
  memset(out, 0, sizeof *out);
  uint8_t *buf = j_scratch(fs, 0);
  if (!buf) return -ENOMEM;
  int rc = j_read_lblk(fs, 0, buf);
  if (rc) return rc;

  if (rd_be32(buf + 0) != JBD2_MAGIC_NUMBER) return -EINVAL;
  uint32_t btype = rd_be32(buf + 4);
  if (btype != JBD2_SUPERBLOCK_V1 && btype != JBD2_SUPERBLOCK_V2)
    return -EINVAL;

  out->blocktype = btype;
  out->blocksize = rd_be32(buf + 0x0C);
  out->maxlen = rd_be32(buf + 0x10);
  out->first = rd_be32(buf + 0x14);
  out->sequence = rd_be32(buf + 0x18);
  out->start = rd_be32(buf + 0x1C);

  if (out->blocksize != fs->bs || out->maxlen < 2 || out->first < 1 ||
      out->first >= out->maxlen)
    return -EINVAL;
  if (out->start != 0 && (out->start < out->first || out->start >= out->maxlen))
    return -EINVAL;

  if (btype == JBD2_SUPERBLOCK_V2) {
    out->feat_compat = rd_be32(buf + 0x24);
    out->feat_incompat = rd_be32(buf + 0x28);
    out->feat_ro_compat = rd_be32(buf + 0x2C);
    memcpy(out->uuid, buf + 0x30, 16);
    out->checksum_type = buf[0x50];

    if (out->feat_incompat & ~(JBD2_KNOWN_INCOMPAT |
                               JBD2_FEATURE_INCOMPAT_FAST_COMMIT))
      return -ENOTSUP;

    out->is_64bit = (out->feat_incompat & JBD2_FEATURE_INCOMPAT_64BIT) != 0;
    out->csum_v3 = (out->feat_incompat & JBD2_FEATURE_INCOMPAT_CSUM_V3) != 0;
    out->has_csum = (out->feat_incompat &
                     (JBD2_FEATURE_INCOMPAT_CSUM_V2 |
                      JBD2_FEATURE_INCOMPAT_CSUM_V3)) != 0;

    if (out->has_csum) {
      if (out->checksum_type != JBD2_CRC32C_CHKSUM) return -ENOTSUP;
      uint32_t want = rd_be32(buf + 0xFC);
      uint32_t got = j_sb_csum(buf);
      if (want != got) return -EIO;
      out->csum_seed = ext4_crc32c(~0u, out->uuid, 16);
    }
  }
  return 0;
}

/* ======================================================================== */
/* Tag parsing & revoke tracking                                            */
/* ======================================================================== */

struct j_tag {
  uint64_t blocknr;
  uint32_t flags;
  uint32_t csum;
  uint32_t size;
};

static int j_parse_tag(const struct jbd2_sb *jsb, const uint8_t *p,
                       uint32_t avail, struct j_tag *t) {
  if (jsb->csum_v3) {
    if (avail < 16u) return -EIO;
    uint32_t lo = rd_be32(p + 0);
    t->flags = rd_be32(p + 4);
    uint32_t hi = rd_be32(p + 8);
    t->csum = rd_be32(p + 12);
    t->blocknr = jsb->is_64bit ? (((uint64_t)hi << 32) | lo) : (uint64_t)lo;
    t->size = 16u;
  } else {
    uint32_t base = jsb->is_64bit ? 12u : 8u;
    if (avail < base) return -EIO;
    uint32_t lo = rd_be32(p + 0);
    t->csum = rd_be16(p + 4);
    t->flags = rd_be16(p + 6);
    uint32_t hi = jsb->is_64bit ? rd_be32(p + 8) : 0u;
    t->blocknr = jsb->is_64bit ? (((uint64_t)hi << 32) | lo) : (uint64_t)lo;
    t->size = base;
  }
  if (!(t->flags & JBD2_FLAG_SAME_UUID)) {
    if (avail < t->size + 16u) return -EIO;
    t->size += 16u;
  }
  return 0;
}

struct j_revoke_ent {
  uint64_t blk;
  uint32_t seq;
  uint32_t pad;
};

#define J_REV_CAP 512u /* 2 x 4K scratch buffers */

static void j_revoke_add(struct j_revoke_ent *ents, uint32_t *nents,
                         int *overflow, uint64_t blk, uint32_t seq) {
  for (uint32_t i = 0; i < *nents; i++) {
    if (ents[i].blk == blk) {
      if ((int32_t)(seq - ents[i].seq) > 0) ents[i].seq = seq;
      return;
    }
  }
  if (*nents < J_REV_CAP) {
    ents[*nents].blk = blk;
    ents[*nents].seq = seq;
    ents[*nents].pad = 0;
    (*nents)++;
  } else {
    *overflow = 1;
  }
}

static int j_is_revoked(struct ext2_fs *fs, const struct jbd2_sb *jsb,
                        const struct j_revoke_ent *ents, uint32_t nents,
                        int overflow, uint64_t blk, uint32_t write_seq,
                        uint32_t end_seq, uint32_t start_jblk) {
  for (uint32_t i = 0; i < nents; i++) {
    if (ents[i].blk == blk && (int32_t)(ents[i].seq - write_seq) > 0)
      return 1;
  }
  if (!overflow) return 0;

  /* Overflow fallback: scan journal revoke blocks up to end_seq. */
  uint8_t *rbuf = j_scratch(fs, 1);
  if (!rbuf) return 0;
  uint32_t jblk = start_jblk;
  uint32_t seq = jsb->sequence;
  uint32_t steps = 0;
  uint32_t tag_limit = jsb->has_csum ? (fs->bs - 4u) : fs->bs;

  while (steps++ < jsb->maxlen && (int32_t)(end_seq - seq) >= 0) {
    if (j_read_lblk(fs, jblk, rbuf) != 0) break;
    if (rd_be32(rbuf + 0) != JBD2_MAGIC_NUMBER || rd_be32(rbuf + 8) != seq)
      break;
    uint32_t btype = rd_be32(rbuf + 4);
    if (btype == JBD2_DESCRIPTOR_BLOCK) {
      uint32_t off = 12u;
      while (off < tag_limit) {
        struct j_tag t;
        if (j_parse_tag(jsb, rbuf + off, tag_limit - off, &t) != 0) break;
        jblk = j_next(jsb, jblk);
        off += t.size;
        if (t.flags & JBD2_FLAG_LAST_TAG) break;
      }
      jblk = j_next(jsb, jblk);
    } else if (btype == JBD2_REVOKE_BLOCK) {
      if ((int32_t)(seq - write_seq) > 0) {
        uint32_t rcount = rd_be32(rbuf + 12);
        uint32_t esz = jsb->is_64bit ? 8u : 4u;
        if (rcount <= tag_limit) {
          for (uint32_t off = 16u; off + esz <= rcount; off += esz) {
            uint64_t rblk = jsb->is_64bit ? rd_be64(rbuf + off)
                                          : (uint64_t)rd_be32(rbuf + off);
            if (rblk == blk) return 1;
          }
        }
      }
      jblk = j_next(jsb, jblk);
    } else if (btype == JBD2_COMMIT_BLOCK) {
      seq++;
      jblk = j_next(jsb, jblk);
    } else {
      break;
    }
  }
  return 0;
}

/* ======================================================================== */
/* JBD2 journal replay                                                      */
/* ======================================================================== */

int jbd2_replay(struct ext2_fs *fs, struct jbd2_replay_stats *st) {
  if (!fs) return -EINVAL;
  struct jbd2_replay_stats local;
  memset(&local, 0, sizeof local);

  struct jbd2_sb jsb;
  int rc = jbd2_read_sb(fs, &jsb);
  if (rc) return rc;

  local.start_seq = jsb.sequence;
  local.end_seq = jsb.sequence;
  local.has_csum = jsb.has_csum;

  uint8_t *blk0 = j_scratch(fs, 0);
  uint8_t *blk1 = j_scratch(fs, 1);
  uint8_t *rev0 = j_scratch(fs, 2);
  uint8_t *rev1 = j_scratch(fs, 3);
  if (!blk0 || !blk1 || !rev0 || !rev1) return -ENOMEM;

  if (jsb.start == 0) {
    /* Clean journal: clear INCOMPAT_RECOVER on ext4 superblock if set. */
    if (fs->feat_incompat & EXT4_FEATURE_INCOMPAT_RECOVER) {
      fs->feat_incompat &= ~(uint32_t)EXT4_FEATURE_INCOMPAT_RECOVER;
      wr_le32(fs->sb_raw + 0x60u, fs->feat_incompat);
      rc = ext2_write_sb(fs);
      if (rc) return rc;
    }
    if (st) *st = local;
    return 0;
  }

  local.was_dirty = 1;
  uint32_t tag_limit = jsb.has_csum ? (fs->bs - 4u) : fs->bs;

  /* Pass 1: SCAN to find last fully committed transaction sequence. */
  uint32_t jblk = jsb.start;
  uint32_t seq = jsb.sequence;
  uint32_t last_commit_seq = 0;
  int has_committed = 0;
  uint32_t steps = 0;

  while (steps++ < jsb.maxlen) {
    if (j_read_lblk(fs, jblk, blk0) != 0) break;
    if (rd_be32(blk0 + 0) != JBD2_MAGIC_NUMBER || rd_be32(blk0 + 8) != seq)
      break;
    uint32_t btype = rd_be32(blk0 + 4);
    if (btype == JBD2_DESCRIPTOR_BLOCK) {
      if (jsb.has_csum) {
        if (rd_be32(blk0 + fs->bs - 4u) !=
            j_block_tail_csum(jsb.csum_seed, blk0, fs->bs))
          break;
      }
      uint32_t off = 12u;
      int bad = 0;
      while (off < tag_limit) {
        struct j_tag t;
        if (j_parse_tag(&jsb, blk0 + off, tag_limit - off, &t) != 0) {
          bad = 1;
          break;
        }
        jblk = j_next(&jsb, jblk);
        steps++;
        if (steps > jsb.maxlen) {
          bad = 1;
          break;
        }
        if (j_read_lblk(fs, jblk, blk1) != 0) {
          bad = 1;
          break;
        }
        if (t.flags & JBD2_FLAG_ESCAPE) wr_be32(blk1, JBD2_MAGIC_NUMBER);
        if (jsb.has_csum) {
          uint32_t c = j_tag_data_csum(jsb.csum_seed, seq, blk1, fs->bs);
          if (jsb.csum_v3) {
            if (c != t.csum) {
              bad = 1;
              break;
            }
          } else if ((c & 0xFFFFu) != (t.csum & 0xFFFFu)) {
            bad = 1;
            break;
          }
        }
        off += t.size;
        if (t.flags & JBD2_FLAG_LAST_TAG) break;
      }
      if (bad) break;
      jblk = j_next(&jsb, jblk);
    } else if (btype == JBD2_REVOKE_BLOCK) {
      if (jsb.has_csum) {
        if (rd_be32(blk0 + fs->bs - 4u) !=
            j_block_tail_csum(jsb.csum_seed, blk0, fs->bs))
          break;
      }
      uint32_t rcount = rd_be32(blk0 + 12);
      if (rcount < 16u || rcount > tag_limit) break;
      jblk = j_next(&jsb, jblk);
    } else if (btype == JBD2_COMMIT_BLOCK) {
      if (jsb.has_csum) {
        uint32_t want = rd_be32(blk0 + 0x10u);
        uint32_t got = j_commit_csum(jsb.csum_seed, blk0, fs->bs);
        if (want != got) break;
      }
      last_commit_seq = seq;
      has_committed = 1;
      seq++;
      jblk = j_next(&jsb, jblk);
    } else {
      break;
    }
  }

  /* Pass 2: REVOKE collection across committed transactions. */
  struct j_revoke_ent *revs = (struct j_revoke_ent *)rev0;
  /* rev0 and rev1 are two separate 4K pages; only use contiguous rev0 (256
   * entries) to avoid assuming adjacency across alloc_buf calls. */
  uint32_t nrevs = 0;
  int rev_overflow = 0;
  (void)rev1;
  uint32_t rev_cap = 4096u / (uint32_t)sizeof(struct j_revoke_ent);
  if (rev_cap > J_REV_CAP) rev_cap = J_REV_CAP;

  if (has_committed) {
    jblk = jsb.start;
    seq = jsb.sequence;
    steps = 0;
    while (steps++ < jsb.maxlen && (int32_t)(last_commit_seq - seq) >= 0) {
      if (j_read_lblk(fs, jblk, blk0) != 0) break;
      if (rd_be32(blk0 + 0) != JBD2_MAGIC_NUMBER || rd_be32(blk0 + 8) != seq)
        break;
      uint32_t btype = rd_be32(blk0 + 4);
      if (btype == JBD2_DESCRIPTOR_BLOCK) {
        uint32_t off = 12u;
        while (off < tag_limit) {
          struct j_tag t;
          if (j_parse_tag(&jsb, blk0 + off, tag_limit - off, &t) != 0) break;
          jblk = j_next(&jsb, jblk);
          off += t.size;
          if (t.flags & JBD2_FLAG_LAST_TAG) break;
        }
        jblk = j_next(&jsb, jblk);
      } else if (btype == JBD2_REVOKE_BLOCK) {
        uint32_t rcount = rd_be32(blk0 + 12);
        uint32_t esz = jsb.is_64bit ? 8u : 4u;
        if (rcount <= tag_limit) {
          for (uint32_t off = 16u; off + esz <= rcount; off += esz) {
            uint64_t rblk = jsb.is_64bit ? rd_be64(blk0 + off)
                                          : (uint64_t)rd_be32(blk0 + off);
            if (nrevs < rev_cap) {
              j_revoke_add(revs, &nrevs, &rev_overflow, rblk, seq);
            } else {
              /* Update existing entry or mark overflow. */
              int updated = 0;
              for (uint32_t i = 0; i < nrevs; i++) {
                if (revs[i].blk == rblk) {
                  if ((int32_t)(seq - revs[i].seq) > 0) revs[i].seq = seq;
                  updated = 1;
                  break;
                }
              }
              if (!updated) rev_overflow = 1;
            }
          }
        }
        jblk = j_next(&jsb, jblk);
      } else if (btype == JBD2_COMMIT_BLOCK) {
        seq++;
        jblk = j_next(&jsb, jblk);
      } else {
        break;
      }
    }

    /* Pass 3: REPLAY committed non-revoked blocks to their home locations. */
    jblk = jsb.start;
    seq = jsb.sequence;
    steps = 0;
    while (steps++ < jsb.maxlen && (int32_t)(last_commit_seq - seq) >= 0) {
      rc = j_read_lblk(fs, jblk, blk0);
      if (rc) return rc;
      if (rd_be32(blk0 + 0) != JBD2_MAGIC_NUMBER || rd_be32(blk0 + 8) != seq)
        break;
      uint32_t btype = rd_be32(blk0 + 4);
      if (btype == JBD2_DESCRIPTOR_BLOCK) {
        uint32_t off = 12u;
        while (off < tag_limit) {
          struct j_tag t;
          if (j_parse_tag(&jsb, blk0 + off, tag_limit - off, &t) != 0)
            return -EIO;
          jblk = j_next(&jsb, jblk);
          if (j_is_revoked(fs, &jsb, revs, nrevs, rev_overflow, t.blocknr, seq,
                           last_commit_seq, jsb.start)) {
            local.blocks_revoked++;
          } else {
            if (t.blocknr >= fs->blocks_count) return -EIO;
            rc = j_read_lblk(fs, jblk, blk1);
            if (rc) return rc;
            if (t.flags & JBD2_FLAG_ESCAPE) wr_be32(blk1, JBD2_MAGIC_NUMBER);
            rc = ext2_dev_write_blk(fs, t.blocknr, blk1);
            if (rc) return rc;
            local.blocks_replayed++;
          }
          off += t.size;
          if (t.flags & JBD2_FLAG_LAST_TAG) break;
        }
        jblk = j_next(&jsb, jblk);
      } else if (btype == JBD2_REVOKE_BLOCK) {
        jblk = j_next(&jsb, jblk);
      } else if (btype == JBD2_COMMIT_BLOCK) {
        local.txns_replayed++;
        local.end_seq = seq;
        seq++;
        jblk = j_next(&jsb, jblk);
      } else {
        break;
      }
    }
  }

  /* Reset journal superblock: s_start = 0, bump s_sequence. */
  rc = j_read_lblk(fs, 0, blk0);
  if (rc) return rc;
  uint32_t next_seq = has_committed ? (last_commit_seq + 1u) : jsb.sequence;
  wr_be32(blk0 + 0x18u, next_seq);
  wr_be32(blk0 + 0x1Cu, 0u);
  if (jsb.has_csum) wr_be32(blk0 + 0xFCu, j_sb_csum(blk0));
  rc = j_write_lblk(fs, 0, blk0);
  if (rc) return rc;

  /* Re-read primary superblock in case replay overwrote block 0/1, then clear
   * INCOMPAT_RECOVER and update s_checksum. */
  if (fs->dev.read(fs->dev.ctx, 2, fs->sb_raw, 2) != 0) return -EIO;
  fs->feat_incompat = rd_le32(fs->sb_raw + 0x60u);
  if (fs->feat_incompat & EXT4_FEATURE_INCOMPAT_RECOVER) {
    fs->feat_incompat &= ~(uint32_t)EXT4_FEATURE_INCOMPAT_RECOVER;
    wr_le32(fs->sb_raw + 0x60u, fs->feat_incompat);
  }
  rc = ext2_write_sb(fs);
  if (rc) return rc;

  ext2_inval_cache(fs);

  fs->j_seq = next_seq;
  fs->j_head = jsb.first;

  if (st) *st = local;
  return 0;
}

/* ======================================================================== */
/* Runtime journal initialization, transaction commit, and checkpoint       */
/* ======================================================================== */

int jbd2_init(struct ext2_fs *fs) {
  if (!fs || !(fs->feat_compat & EXT3_FEATURE_COMPAT_HAS_JOURNAL))
    return -EINVAL;
  struct jbd2_sb jsb;
  int rc = jbd2_read_sb(fs, &jsb);
  if (rc) return rc;

  fs->j_seq = jsb.sequence;
  fs->j_first = jsb.first;
  fs->j_maxlen = jsb.maxlen;
  fs->j_head = jsb.start ? jsb.start : jsb.first;
  fs->j_csum_seed = jsb.csum_seed;
  fs->j_feat_incompat = jsb.feat_incompat;
  fs->j_active = 1;
  return 0;
}

static int j_write_sb_state(struct ext2_fs *fs, uint32_t seq, uint32_t start) {
  uint8_t *blk0 = j_scratch(fs, 0);
  if (!blk0) return -ENOMEM;
  int rc = j_read_lblk(fs, 0, blk0);
  if (rc) return rc;
  wr_be32(blk0 + 0x18u, seq);
  wr_be32(blk0 + 0x1Cu, start);
  uint32_t btype = rd_be32(blk0 + 4);
  if (btype == JBD2_SUPERBLOCK_V2) {
    uint32_t inc = rd_be32(blk0 + 0x28u);
    if (inc & (JBD2_FEATURE_INCOMPAT_CSUM_V2 | JBD2_FEATURE_INCOMPAT_CSUM_V3))
      wr_be32(blk0 + 0xFCu, j_sb_csum(blk0));
  }
  return j_write_lblk(fs, 0, blk0);
}

int jbd2_commit_blocks(struct ext2_fs *fs, const uint64_t *blks,
                       const uint8_t *const *bufs, uint32_t nblks) {
  if (!fs || !fs->j_active) return -EINVAL;
  if (nblks == 0) return 0;

  int has_csum = (fs->j_feat_incompat &
                  (JBD2_FEATURE_INCOMPAT_CSUM_V2 |
                   JBD2_FEATURE_INCOMPAT_CSUM_V3)) != 0;
  int csum_v3 = (fs->j_feat_incompat & JBD2_FEATURE_INCOMPAT_CSUM_V3) != 0;
  int is_64 = (fs->j_feat_incompat & JBD2_FEATURE_INCOMPAT_64BIT) != 0;

  uint32_t tag_sz = csum_v3 ? 16u : (is_64 ? 12u : 8u);
  uint32_t tag_limit = has_csum ? (fs->bs - 4u) : fs->bs;
  uint32_t tags_per_desc = (tag_limit - 12u) / tag_sz;
  if (tags_per_desc == 0) return -EINVAL;

  uint32_t ndesc = (nblks + tags_per_desc - 1u) / tags_per_desc;
  uint32_t need = ndesc + nblks + 1u;
  uint32_t j_avail = fs->j_maxlen - fs->j_first;
  if (need > j_avail) return -ENOSPC;

  uint8_t *dbuf = j_scratch(fs, 0);
  uint8_t *cbuf = j_scratch(fs, 1);
  if (!dbuf || !cbuf) return -ENOMEM;

  /* Wrap head if needed (safe: previous transaction is already checkpointed). */
  if (fs->j_head < fs->j_first || fs->j_head + need > fs->j_maxlen)
    fs->j_head = fs->j_first;

  uint32_t txn_start = fs->j_head;
  uint32_t cur = txn_start;
  uint32_t seq = fs->j_seq;

  uint32_t idx = 0;
  while (idx < nblks) {
    uint32_t batch = nblks - idx;
    if (batch > tags_per_desc) batch = tags_per_desc;

    memset(dbuf, 0, fs->bs);
    wr_be32(dbuf + 0, JBD2_MAGIC_NUMBER);
    wr_be32(dbuf + 4, JBD2_DESCRIPTOR_BLOCK);
    wr_be32(dbuf + 8, seq);

    uint32_t desc_jblk = cur;
    cur++;

    uint32_t off = 12u;
    for (uint32_t k = 0; k < batch; k++) {
      const uint8_t *src = bufs[idx + k];
      uint64_t home = blks[idx + k];
      uint32_t tflags = JBD2_FLAG_SAME_UUID;
      if (k == batch - 1u) tflags |= JBD2_FLAG_LAST_TAG;

      int esc = (rd_be32(src) == JBD2_MAGIC_NUMBER);
      if (esc) tflags |= JBD2_FLAG_ESCAPE;

      uint32_t dcsum = has_csum
                           ? j_tag_data_csum(fs->j_csum_seed, seq, src, fs->bs)
                           : 0u;

      if (csum_v3) {
        wr_be32(dbuf + off + 0, (uint32_t)home);
        wr_be32(dbuf + off + 4, tflags);
        wr_be32(dbuf + off + 8, is_64 ? (uint32_t)(home >> 32) : 0u);
        wr_be32(dbuf + off + 12, dcsum);
      } else {
        wr_be32(dbuf + off + 0, (uint32_t)home);
        wr_be16(dbuf + off + 4, (uint16_t)(dcsum & 0xFFFFu));
        wr_be16(dbuf + off + 6, (uint16_t)tflags);
        if (is_64) wr_be32(dbuf + off + 8, (uint32_t)(home >> 32));
      }
      off += tag_sz;

      /* Write journaled block data (escaping magic bytes if needed). */
      int rc;
      if (esc) {
        memcpy(cbuf, src, fs->bs);
        cbuf[0] = cbuf[1] = cbuf[2] = cbuf[3] = 0;
        rc = j_write_lblk(fs, cur, cbuf);
      } else {
        rc = j_write_lblk(fs, cur, src);
      }
      if (rc) return rc;
      cur++;
    }

    if (has_csum)
      wr_be32(dbuf + fs->bs - 4u,
              j_block_tail_csum(fs->j_csum_seed, dbuf, fs->bs));

    int rc = j_write_lblk(fs, desc_jblk, dbuf);
    if (rc) return rc;
    idx += batch;
  }

  /* Write commit block. */
  memset(cbuf, 0, fs->bs);
  wr_be32(cbuf + 0, JBD2_MAGIC_NUMBER);
  wr_be32(cbuf + 4, JBD2_COMMIT_BLOCK);
  wr_be32(cbuf + 8, seq);
  if (has_csum)
    wr_be32(cbuf + 0x10u, j_commit_csum(fs->j_csum_seed, cbuf, fs->bs));
  int rc = j_write_lblk(fs, cur, cbuf);
  if (rc) return rc;
  cur++;

  /* Record committed transaction in journal superblock (s_start = txn_start). */
  rc = j_write_sb_state(fs, seq, txn_start);
  if (rc) return rc;

  fs->j_head = (cur >= fs->j_maxlen) ? fs->j_first : cur;
  return 0;
}

int jbd2_checkpoint_clear(struct ext2_fs *fs) {
  if (!fs || !fs->j_active) return -EINVAL;
  fs->j_seq++;
  return j_write_sb_state(fs, fs->j_seq, 0u);
}
