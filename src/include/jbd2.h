#ifndef JBD2_H
#define JBD2_H

#include <stddef.h>
#include <stdint.h>
#include "ext2.h"

/*
 * jbd2.h - JBD2 (Journaling Block Device v2) replay and commit support
 * for HobbyOS ext4.
 *
 * All on-disk JBD2 headers/fields are BIG-ENDIAN.
 */

#define EXT4_JOURNAL_INO 8u

#define JBD2_MAGIC_NUMBER 0xC03B3998u

/* Journal header block types (h_blocktype) */
#define JBD2_DESCRIPTOR_BLOCK 1u
#define JBD2_COMMIT_BLOCK     2u
#define JBD2_SUPERBLOCK_V1    3u
#define JBD2_SUPERBLOCK_V2    4u
#define JBD2_REVOKE_BLOCK     5u

/* Descriptor block tag flags (t_flags) */
#define JBD2_FLAG_ESCAPE    0x01u
#define JBD2_FLAG_SAME_UUID 0x02u
#define JBD2_FLAG_DELETED   0x04u
#define JBD2_FLAG_LAST_TAG  0x08u

/* Journal superblock incompatible features (s_feature_incompat) */
#define JBD2_FEATURE_INCOMPAT_REVOKE       0x00000001u
#define JBD2_FEATURE_INCOMPAT_64BIT        0x00000002u
#define JBD2_FEATURE_INCOMPAT_ASYNC_COMMIT 0x00000004u
#define JBD2_FEATURE_INCOMPAT_CSUM_V2      0x00000008u
#define JBD2_FEATURE_INCOMPAT_CSUM_V3      0x00000010u
#define JBD2_FEATURE_INCOMPAT_FAST_COMMIT  0x00000020u

#define JBD2_KNOWN_INCOMPAT (JBD2_FEATURE_INCOMPAT_REVOKE | \
                             JBD2_FEATURE_INCOMPAT_64BIT | \
                             JBD2_FEATURE_INCOMPAT_ASYNC_COMMIT | \
                             JBD2_FEATURE_INCOMPAT_CSUM_V2 | \
                             JBD2_FEATURE_INCOMPAT_CSUM_V3)

/* Checksum algorithm IDs (s_checksum_type) */
#define JBD2_CRC32C_CHKSUM 4u

struct jbd2_sb {
  uint32_t blocktype;
  uint32_t blocksize;
  uint32_t maxlen;
  uint32_t first;
  uint32_t sequence;
  uint32_t start;
  uint32_t feat_compat;
  uint32_t feat_incompat;
  uint32_t feat_ro_compat;
  uint8_t  uuid[16];
  uint8_t  checksum_type;
  uint32_t csum_seed;
  int      has_csum;   /* CSUM_V2 or CSUM_V3 */
  int      csum_v3;    /* CSUM_V3 */
  int      is_64bit;   /* JBD2_FEATURE_INCOMPAT_64BIT */
};

struct jbd2_replay_stats {
  uint32_t txns_replayed;
  uint32_t blocks_replayed;
  uint32_t blocks_revoked;
  uint32_t start_seq;
  uint32_t end_seq;
  int      was_dirty;
  int      has_csum;
};

/* Read and validate the journal superblock from inode 8 block 0.
 * Returns 0 on success, -errno on invalid journal/magic/checksum/I/O. */
int jbd2_read_sb(struct ext2_fs *fs, struct jbd2_sb *out);

/* Replay committed, non-revoked transactions from the journal, flush them
 * to home blocks, reset s_start=0, bump s_sequence, and clear INCOMPAT_RECOVER
 * in the ext4 superblock.
 * Returns 0 on success (including clean/empty journal), -errno on failure. */
int jbd2_replay(struct ext2_fs *fs, struct jbd2_replay_stats *st);

/* Initialize journal runtime state on an RW-mounted filesystem. */
int jbd2_init(struct ext2_fs *fs);

/* Write a set of metadata blocks [0..nblks) as a complete JBD2 transaction
 * (descriptor block(s) + journaled data blocks + commit block) and mark
 * s_start != 0 in the journal superblock. */
int jbd2_commit_blocks(struct ext2_fs *fs, const uint64_t *blks,
                       const uint8_t *const *bufs, uint32_t nblks);

/* Mark the journal clean (s_start = 0, bump s_sequence) after home blocks
 * have been checkpointed. */
int jbd2_checkpoint_clear(struct ext2_fs *fs);

#endif /* JBD2_H */
