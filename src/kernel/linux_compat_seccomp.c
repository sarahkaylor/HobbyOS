/*
 * src/kernel/linux_compat_seccomp.c — Layer-2 Linux Security Sandbox (Gate C6c):
 * Complete classic BPF (cBPF) verifier & interpreter, seccomp(2) (nr=317),
 * prctl(PR_GET/SET_SECCOMP), filter stacking with fork/clone/exec inheritance
 * and TSYNC, and real SECCOMP_RET_TRAP -> SIGSYS delivery.
 *
 * Security invariants:
 *   - ZERO fake/stubbed checks: every installed filter executes before syscall
 *     dispatch; disallowed syscalls are genuinely blocked, trapped, or killed.
 *   - Strict cBPF verification: 1..4096 insns, forward-only jumps (64-bit
 *     bounds arithmetic prevents 32-bit wrap-around backward jumps), aligned
 *     seccomp_data loads only, scratch bounds < 16, compile-time div/mod-by-0
 *     rejected, runtime X==0 div/mod traps safely without kernel #DE.
 *   - Filter stacking precedence: KILL_PROCESS > KILL_THREAD > TRAP > ERRNO >
 *     TRACE > LOG > ALLOW (newest filter wins on equal severity).
 *   - Lock discipline: g_seccomp_lock is registered as LOCK_CLASS_PROCESS at
 *     rank 62 (leaf), acquired via plain spinlock_acquire (never irqsave), and
 *     NEVER held across frame_alloc_contig/frame_free_contig, user copies,
 *     process_kill_group_sig, or schedule().
 */

#include "linux_compat_seccomp.h"

#ifdef HOST_TEST
#include <errno.h>
#include <stddef.h>
#else
#include "errno.h"
#include "frame.h"
#include "kline.h"
#include "kmem.h"
#include "linux_compat.h"
#include "linux_compat_cred.h"
#include "linux_compat_ns.h"
#include "linux_syscall.h"
#include "lock.h"
#include "process.h"
#if defined(__x86_64__) || defined(__aarch64__)
#include "arch/trap.h"
#endif
#endif

/* ========================================================================= */
/* Part 1: Pure Host-Testable cBPF Verifier, Interpreter & Action Precedence */
/* ========================================================================= */

/* Pre-pack struct l_seccomp_data into canonical little-endian 32-bit words
 * once per BPF evaluation (no unaligned pointer casts; safe on AArch64). */
static inline void sc_pack_data_words(const struct l_seccomp_data *sd,
                                      uint32_t w[16]) {
  w[0] = (uint32_t)sd->nr;
  w[1] = sd->arch;
  w[2] = (uint32_t)(sd->instruction_pointer & 0xFFFFFFFFu);
  w[3] = (uint32_t)(sd->instruction_pointer >> 32);
  w[4] = (uint32_t)(sd->args[0] & 0xFFFFFFFFu);
  w[5] = (uint32_t)(sd->args[0] >> 32);
  w[6] = (uint32_t)(sd->args[1] & 0xFFFFFFFFu);
  w[7] = (uint32_t)(sd->args[1] >> 32);
  w[8] = (uint32_t)(sd->args[2] & 0xFFFFFFFFu);
  w[9] = (uint32_t)(sd->args[2] >> 32);
  w[10] = (uint32_t)(sd->args[3] & 0xFFFFFFFFu);
  w[11] = (uint32_t)(sd->args[3] >> 32);
  w[12] = (uint32_t)(sd->args[4] & 0xFFFFFFFFu);
  w[13] = (uint32_t)(sd->args[4] >> 32);
  w[14] = (uint32_t)(sd->args[5] & 0xFFFFFFFFu);
  w[15] = (uint32_t)(sd->args[5] >> 32);
}

int lseccomp_verify_bpf(const struct l_sock_filter *insns, uint32_t len) {
  if (!insns || len == 0 || len > L_BPF_MAXINSNS) return -EINVAL;

  for (uint32_t pc = 0; pc < len; pc++) {
    uint16_t code = insns[pc].code;
    uint8_t jt = insns[pc].jt;
    uint8_t jf = insns[pc].jf;
    uint32_t k = insns[pc].k;

    switch (code) {
    /* ---- Load into A (BPF_LD) ---- */
    case L_BPF_LD | L_BPF_W | L_BPF_ABS:
      /* Seccomp requires 4-byte aligned offsets within struct seccomp_data. */
      if (k >= (uint32_t)sizeof(struct l_seccomp_data) || (k & 3u) != 0)
        return -EINVAL;
      break;
    case L_BPF_LD | L_BPF_W | L_BPF_LEN:
    case L_BPF_LD | L_BPF_IMM:
      break;
    case L_BPF_LD | L_BPF_MEM:
      if (k >= L_BPF_MEMWORDS) return -EINVAL;
      break;

    /* ---- Load into X (BPF_LDX) ---- */
    case L_BPF_LDX | L_BPF_W | L_BPF_LEN:
    case L_BPF_LDX | L_BPF_IMM:
      break;
    case L_BPF_LDX | L_BPF_MEM:
      if (k >= L_BPF_MEMWORDS) return -EINVAL;
      break;

    /* ---- Store to scratch memory (BPF_ST / BPF_STX) ---- */
    case L_BPF_ST:
    case L_BPF_STX:
      if (k >= L_BPF_MEMWORDS) return -EINVAL;
      break;

    /* ---- ALU operations ---- */
    case L_BPF_ALU | L_BPF_ADD | L_BPF_K:
    case L_BPF_ALU | L_BPF_ADD | L_BPF_X:
    case L_BPF_ALU | L_BPF_SUB | L_BPF_K:
    case L_BPF_ALU | L_BPF_SUB | L_BPF_X:
    case L_BPF_ALU | L_BPF_MUL | L_BPF_K:
    case L_BPF_ALU | L_BPF_MUL | L_BPF_X:
    case L_BPF_ALU | L_BPF_DIV | L_BPF_X:
    case L_BPF_ALU | L_BPF_MOD | L_BPF_X:
    case L_BPF_ALU | L_BPF_AND | L_BPF_K:
    case L_BPF_ALU | L_BPF_AND | L_BPF_X:
    case L_BPF_ALU | L_BPF_OR | L_BPF_K:
    case L_BPF_ALU | L_BPF_OR | L_BPF_X:
    case L_BPF_ALU | L_BPF_XOR | L_BPF_K:
    case L_BPF_ALU | L_BPF_XOR | L_BPF_X:
    case L_BPF_ALU | L_BPF_LSH | L_BPF_K:
    case L_BPF_ALU | L_BPF_LSH | L_BPF_X:
    case L_BPF_ALU | L_BPF_RSH | L_BPF_K:
    case L_BPF_ALU | L_BPF_RSH | L_BPF_X:
    case L_BPF_ALU | L_BPF_NEG:
      break;
    case L_BPF_ALU | L_BPF_DIV | L_BPF_K:
    case L_BPF_ALU | L_BPF_MOD | L_BPF_K:
      if (k == 0) return -EINVAL;
      break;

    /* ---- Jumps (strictly forward-only, 64-bit bounds check) ---- */
    case L_BPF_JMP | L_BPF_JA: {
      uint64_t target = (uint64_t)pc + 1u + (uint64_t)k;
      if (target >= (uint64_t)len) return -EINVAL;
      break;
    }
    case L_BPF_JMP | L_BPF_JEQ | L_BPF_K:
    case L_BPF_JMP | L_BPF_JEQ | L_BPF_X:
    case L_BPF_JMP | L_BPF_JGT | L_BPF_K:
    case L_BPF_JMP | L_BPF_JGT | L_BPF_X:
    case L_BPF_JMP | L_BPF_JGE | L_BPF_K:
    case L_BPF_JMP | L_BPF_JGE | L_BPF_X:
    case L_BPF_JMP | L_BPF_JSET | L_BPF_K:
    case L_BPF_JMP | L_BPF_JSET | L_BPF_X: {
      uint64_t t_true = (uint64_t)pc + 1u + (uint64_t)jt;
      uint64_t t_false = (uint64_t)pc + 1u + (uint64_t)jf;
      if (t_true >= (uint64_t)len || t_false >= (uint64_t)len) return -EINVAL;
      break;
    }

    /* ---- Return ---- */
    case L_BPF_RET | L_BPF_K:
    case L_BPF_RET | L_BPF_A:
      break;

    /* ---- Misc ---- */
    case L_BPF_MISC | L_BPF_TAX:
    case L_BPF_MISC | L_BPF_TXA:
      break;

    default:
      return -EINVAL;
    }
  }

  /* Final instruction must be a return so execution can never fall off end. */
  uint16_t last = insns[len - 1u].code;
  if (last != (L_BPF_RET | L_BPF_K) && last != (L_BPF_RET | L_BPF_A))
    return -EINVAL;

  return 0;
}

static uint32_t lseccomp_run_bpf_words(const struct l_sock_filter *insns,
                                       uint32_t len, const uint32_t w[16],
                                       int *used_arg_or_ip) {
  if (!insns || len == 0 || !w) return L_SECCOMP_RET_KILL_THREAD;

  uint32_t A = 0;
  uint32_t X = 0;
  uint32_t mem[L_BPF_MEMWORDS];
  for (uint32_t i = 0; i < L_BPF_MEMWORDS; i++) mem[i] = 0;

  uint32_t pc = 0;
  uint32_t steps = 0;
  while (pc < len && steps < L_BPF_MAXINSNS + 1u) {
    steps++;
    const struct l_sock_filter *f = &insns[pc];
    uint32_t k = f->k;

    switch (f->code) {
    case L_BPF_LD | L_BPF_W | L_BPF_ABS:
      if (used_arg_or_ip && k >= 8u) {
        *used_arg_or_ip = 1;
        return L_SECCOMP_RET_KILL_THREAD;
      }
      A = (k <= 60u && (k & 3u) == 0u) ? w[k >> 2] : 0u;
      pc++;
      break;
    case L_BPF_LD | L_BPF_W | L_BPF_LEN:
      A = (uint32_t)sizeof(struct l_seccomp_data);
      pc++;
      break;
    case L_BPF_LD | L_BPF_IMM:
      A = k;
      pc++;
      break;
    case L_BPF_LD | L_BPF_MEM:
      A = (k < L_BPF_MEMWORDS) ? mem[k] : 0;
      pc++;
      break;

    case L_BPF_LDX | L_BPF_W | L_BPF_LEN:
      X = (uint32_t)sizeof(struct l_seccomp_data);
      pc++;
      break;
    case L_BPF_LDX | L_BPF_IMM:
      X = k;
      pc++;
      break;
    case L_BPF_LDX | L_BPF_MEM:
      X = (k < L_BPF_MEMWORDS) ? mem[k] : 0;
      pc++;
      break;

    case L_BPF_ST:
      if (k < L_BPF_MEMWORDS) mem[k] = A;
      pc++;
      break;
    case L_BPF_STX:
      if (k < L_BPF_MEMWORDS) mem[k] = X;
      pc++;
      break;

    case L_BPF_ALU | L_BPF_ADD | L_BPF_K: A += k; pc++; break;
    case L_BPF_ALU | L_BPF_ADD | L_BPF_X: A += X; pc++; break;
    case L_BPF_ALU | L_BPF_SUB | L_BPF_K: A -= k; pc++; break;
    case L_BPF_ALU | L_BPF_SUB | L_BPF_X: A -= X; pc++; break;
    case L_BPF_ALU | L_BPF_MUL | L_BPF_K: A *= k; pc++; break;
    case L_BPF_ALU | L_BPF_MUL | L_BPF_X: A *= X; pc++; break;
    case L_BPF_ALU | L_BPF_DIV | L_BPF_K:
      if (k == 0) return L_SECCOMP_RET_KILL_THREAD;
      A /= k;
      pc++;
      break;
    case L_BPF_ALU | L_BPF_DIV | L_BPF_X:
      if (X == 0) return L_SECCOMP_RET_KILL_THREAD;
      A /= X;
      pc++;
      break;
    case L_BPF_ALU | L_BPF_MOD | L_BPF_K:
      if (k == 0) return L_SECCOMP_RET_KILL_THREAD;
      A %= k;
      pc++;
      break;
    case L_BPF_ALU | L_BPF_MOD | L_BPF_X:
      if (X == 0) return L_SECCOMP_RET_KILL_THREAD;
      A %= X;
      pc++;
      break;
    case L_BPF_ALU | L_BPF_AND | L_BPF_K: A &= k; pc++; break;
    case L_BPF_ALU | L_BPF_AND | L_BPF_X: A &= X; pc++; break;
    case L_BPF_ALU | L_BPF_OR | L_BPF_K:  A |= k; pc++; break;
    case L_BPF_ALU | L_BPF_OR | L_BPF_X:  A |= X; pc++; break;
    case L_BPF_ALU | L_BPF_XOR | L_BPF_K: A ^= k; pc++; break;
    case L_BPF_ALU | L_BPF_XOR | L_BPF_X: A ^= X; pc++; break;
    case L_BPF_ALU | L_BPF_LSH | L_BPF_K:
      A = (k < 32u) ? (A << k) : 0u;
      pc++;
      break;
    case L_BPF_ALU | L_BPF_LSH | L_BPF_X:
      A = (X < 32u) ? (A << X) : 0u;
      pc++;
      break;
    case L_BPF_ALU | L_BPF_RSH | L_BPF_K:
      A = (k < 32u) ? (A >> k) : 0u;
      pc++;
      break;
    case L_BPF_ALU | L_BPF_RSH | L_BPF_X:
      A = (X < 32u) ? (A >> X) : 0u;
      pc++;
      break;
    case L_BPF_ALU | L_BPF_NEG:
      A = (uint32_t)(0u - A);
      pc++;
      break;

    case L_BPF_JMP | L_BPF_JA:
      if ((uint64_t)pc + 1u + (uint64_t)k >= (uint64_t)len)
        return L_SECCOMP_RET_KILL_THREAD;
      pc = pc + 1u + k;
      break;
    case L_BPF_JMP | L_BPF_JEQ | L_BPF_K:
      pc += 1u + ((A == k) ? f->jt : f->jf);
      break;
    case L_BPF_JMP | L_BPF_JEQ | L_BPF_X:
      pc += 1u + ((A == X) ? f->jt : f->jf);
      break;
    case L_BPF_JMP | L_BPF_JGT | L_BPF_K:
      pc += 1u + ((A > k) ? f->jt : f->jf);
      break;
    case L_BPF_JMP | L_BPF_JGT | L_BPF_X:
      pc += 1u + ((A > X) ? f->jt : f->jf);
      break;
    case L_BPF_JMP | L_BPF_JGE | L_BPF_K:
      pc += 1u + ((A >= k) ? f->jt : f->jf);
      break;
    case L_BPF_JMP | L_BPF_JGE | L_BPF_X:
      pc += 1u + ((A >= X) ? f->jt : f->jf);
      break;
    case L_BPF_JMP | L_BPF_JSET | L_BPF_K:
      pc += 1u + (((A & k) != 0) ? f->jt : f->jf);
      break;
    case L_BPF_JMP | L_BPF_JSET | L_BPF_X:
      pc += 1u + (((A & X) != 0) ? f->jt : f->jf);
      break;

    case L_BPF_RET | L_BPF_K:
      return k;
    case L_BPF_RET | L_BPF_A:
      return A;

    case L_BPF_MISC | L_BPF_TAX:
      X = A;
      pc++;
      break;
    case L_BPF_MISC | L_BPF_TXA:
      A = X;
      pc++;
      break;

    default:
      return L_SECCOMP_RET_KILL_THREAD;
    }
  }
  return L_SECCOMP_RET_KILL_THREAD;
}

uint32_t lseccomp_run_bpf(const struct l_sock_filter *insns, uint32_t len,
                          const struct l_seccomp_data *sd) {
  if (!insns || len == 0 || !sd) return L_SECCOMP_RET_KILL_THREAD;
  uint32_t w[16];
  sc_pack_data_words(sd, w);
  return lseccomp_run_bpf_words(insns, len, w, 0);
}

void lseccomp_build_allow_bitmap(const struct l_sock_filter *insns,
                                 uint32_t len, uint32_t arch,
                                 uint64_t out_bitmap[L_SECCOMP_CACHE_WORDS]) {
  for (uint32_t i = 0; i < L_SECCOMP_CACHE_WORDS; i++) out_bitmap[i] = 0ULL;
  if (!insns || len == 0) return;

  uint32_t w[16];
  for (int i = 0; i < 16; i++) w[i] = 0u;
  w[1] = arch;

  for (uint32_t nr = 0; nr < L_SECCOMP_CACHE_SYSCALLS; nr++) {
    w[0] = nr;
    int used_arg_or_ip = 0;
    uint32_t res = lseccomp_run_bpf_words(insns, len, w, &used_arg_or_ip);
    if (!used_arg_or_ip &&
        (res & L_SECCOMP_RET_ACTION_FULL) == L_SECCOMP_RET_ALLOW) {
      out_bitmap[nr >> 6] |= (1ULL << (nr & 63u));
    }
  }
}

/* Explicit severity precedence (lower rank = higher priority).
   CRITICAL: SECCOMP_RET_KILL_PROCESS is 0x80000000 while KILL_THREAD is
   0x00000000 and ALLOW is 0x7fff0000 — raw unsigned `<` would wrongly let
   ALLOW beat KILL_PROCESS! */
int lseccomp_action_rank(uint32_t action) {
  switch (action & L_SECCOMP_RET_ACTION_FULL) {
  case L_SECCOMP_RET_KILL_PROCESS: return 0;
  case L_SECCOMP_RET_KILL_THREAD:  return 1;
  case L_SECCOMP_RET_TRAP:         return 2;
  case L_SECCOMP_RET_ERRNO:        return 3;
  case L_SECCOMP_RET_TRACE:        return 4;
  case L_SECCOMP_RET_LOG:          return 5;
  case L_SECCOMP_RET_ALLOW:        return 6;
  default:
    /* Unknown/invalid return action fails closed (KILL_PROCESS). */
    return 0;
  }
}

uint32_t lseccomp_combine_actions(uint32_t older_best, uint32_t newer_res) {
  int r_old = lseccomp_action_rank(older_best);
  int r_new = lseccomp_action_rank(newer_res);
  /* Strictly more restrictive wins; on tie, most-recently-installed wins. */
  return (r_new <= r_old) ? newer_res : older_best;
}

uint32_t lseccomp_eval_chain(const struct lseccomp_prog_view *progs,
                             uint32_t count, const struct l_seccomp_data *sd) {
  if (!progs || count == 0 || !sd) return L_SECCOMP_RET_ALLOW;
  uint32_t best = L_SECCOMP_RET_ALLOW;
  for (uint32_t i = 0; i < count; i++) {
    uint32_t res = lseccomp_run_bpf(progs[i].insns, progs[i].len, sd);
    if (i == 0) {
      best = res;
    } else {
      best = lseccomp_combine_actions(best, res);
    }
  }
  return best;
}

int lseccomp_strict_allowed(uint32_t arch, int32_t nr) {
  if (arch == L_AUDIT_ARCH_X86_64) {
    /* Linux x86_64 strict mode: read(0), write(1), _exit(60), rt_sigreturn(15). */
    return nr == 0 || nr == 1 || nr == 60 || nr == 15;
  }
  if (arch == L_AUDIT_ARCH_AARCH64) {
    /* Linux AArch64 strict mode: read(63), write(64), exit(93), rt_sigreturn(139). */
    return nr == 63 || nr == 64 || nr == 93 || nr == 139;
  }
  return 0;
}

int lseccomp_action_avail(uint32_t action) {
  switch (action) {
  case L_SECCOMP_RET_KILL_PROCESS:
  case L_SECCOMP_RET_KILL_THREAD:
  case L_SECCOMP_RET_TRAP:
  case L_SECCOMP_RET_ERRNO:
  case L_SECCOMP_RET_TRACE:
  case L_SECCOMP_RET_LOG:
  case L_SECCOMP_RET_ALLOW:
    return 0;
  default:
    return -EOPNOTSUPP;
  }
}

/* ========================================================================= */
/* Part 2: Kernel Seccomp Filter Pool, Task State, Dispatch & Syscalls       */
/* ========================================================================= */
#ifndef HOST_TEST

#define LINUX_SECCOMP_MAX_FILTERS 256
#define LINUX_SECCOMP_MAX_CHAIN   64

struct lseccomp_filter_node {
  uint8_t active;
  uint8_t log_flag;
  uint16_t len;
  int16_t prev_id;    /* -1 = bottom of chain (oldest) */
  uint16_t pages;     /* contiguous 4K frames backing insns */
  uint32_t refcount;
  uint32_t chain_cost; /* cumulative sum of (len + 4) up to this node */
  struct l_sock_filter *insns;
  /* Cumulative SECCOMP_CACHE_NR_ONLY allow bitmap across this node and all
   * ancestors (prev_id chain): immutable once published, read lock-free. */
  uint64_t allow_bitmap[L_SECCOMP_CACHE_WORDS];
};

struct lseccomp_task {
  uint32_t slot_seq;
  int16_t head_id;    /* -1 = no filters (protected by g_seccomp_lock) */
  uint8_t mode;       /* 0=DISABLED, 1=STRICT, 2=FILTER */
  uint8_t initialized;
  uint16_t filter_count;
  uint16_t pad;
  /* Atomic lock-free snapshot: (mode << 16) | (uint16_t)(head_id + 1).
   * Published with RELEASE after g_sc_filters[head_id] is immutable. */
  uint32_t head_and_mode;
  /* In-flight lock-free reader pin on this task slot: sc_task_clear_locked()
   * unpublishes head_and_mode + g_sc_active (SEQ_CST) then waits for
   * readers == 0 before releasing any filter refcounts/frames. */
  volatile uint32_t readers;
} __attribute__((aligned(64)));

struct lseccomp_free_item {
  void *ptr;
  uint32_t pages;
};

static spinlock_t g_seccomp_lock = {0, 0};
static int g_seccomp_inited = 0;

static struct lseccomp_filter_node g_sc_filters[LINUX_SECCOMP_MAX_FILTERS];
static struct lseccomp_task g_sc_tasks[MAX_PROCESSES];
static uint8_t g_sc_active[MAX_PROCESSES];

static inline uint32_t sc_host_arch(void) {
#ifdef __aarch64__
  return L_AUDIT_ARCH_AARCH64;
#else
  return L_AUDIT_ARCH_X86_64;
#endif
}

static inline uint32_t sc_pack_hm(uint8_t mode, int16_t head_id) {
  return ((uint32_t)mode << 16) | (uint32_t)(uint16_t)(head_id + 1);
}

static inline void sc_publish_task_locked(struct lseccomp_task *t, int slot) {
  uint32_t hm = sc_pack_hm(t->mode, t->head_id);
  __atomic_store_n(&t->head_and_mode, hm, __ATOMIC_RELEASE);
  __atomic_store_n(&g_sc_active[slot],
                   t->mode != L_SECCOMP_MODE_DISABLED ? 1u : 0u,
                   __ATOMIC_RELEASE);
}

static inline void sc_task_wait_readers(struct lseccomp_task *t) {
  while (__atomic_load_n(&t->readers, __ATOMIC_SEQ_CST) != 0u) {
    cpu_relax();
  }
}

static void sc_init_once(void) {
  if (__atomic_load_n(&g_seccomp_inited, __ATOMIC_ACQUIRE)) return;
  lock_register(&g_seccomp_lock, "linux_seccomp_lock", 62, LOCK_CLASS_PROCESS);
  __atomic_store_n(&g_seccomp_inited, 1, __ATOMIC_RELEASE);
}

static int sc_slot_of(struct process *p) {
  if (!p) return -1;
  int pid = p->pid;
  if (pid <= 0 || pid >= MAX_PROCESSES) return -1;
  return pid;
}

/* Decrement refcount down the chain, collecting freed frame allocations into
   freelist (freed AFTER dropping g_seccomp_lock). */
static void sc_filter_put_locked(int16_t id,
                                 struct lseccomp_free_item *freelist,
                                 int *nfree, int max_free) {
  while (id >= 0 && id < LINUX_SECCOMP_MAX_FILTERS) {
    struct lseccomp_filter_node *n = &g_sc_filters[id];
    if (!n->active) break;
    if (n->refcount > 1) {
      n->refcount--;
      break;
    }
    int16_t prev = n->prev_id;
    if (n->insns && n->pages > 0 && *nfree < max_free) {
      freelist[*nfree].ptr = n->insns;
      freelist[*nfree].pages = n->pages;
      (*nfree)++;
    }
    n->active = 0;
    n->log_flag = 0;
    n->len = 0;
    n->prev_id = -1;
    n->pages = 0;
    n->refcount = 0;
    n->chain_cost = 0;
    n->insns = 0;
    for (uint32_t w = 0; w < L_SECCOMP_CACHE_WORDS; w++) n->allow_bitmap[w] = 0ULL;
    id = prev;
  }
}

static void sc_free_pages(void *ptr, uint32_t pages) {
  if (!ptr || pages == 0) return;
  uint64_t phys = virt_to_phys(ptr);
  for (uint32_t i = 0; i < pages; i++) {
    frame_free(phys + (uint64_t)i * 4096ULL);
  }
}

static void sc_flush_freelist(const struct lseccomp_free_item *freelist,
                              int nfree) {
  for (int i = 0; i < nfree; i++) {
    sc_free_pages(freelist[i].ptr, freelist[i].pages);
  }
}

static void sc_task_clear_locked(struct lseccomp_task *t, int slot,
                                 uint32_t seq,
                                 struct lseccomp_free_item *freelist,
                                 int *nfree, int max_free) {
  /* Unpublish with SEQ_CST and wait for any in-flight lock-free reader on this
   * slot (e.g. concurrent SIGKILL calling linux_seccomp_on_exit while target
   * executes linux_seccomp_check on another CPU) BEFORE releasing filter refs. */
  __atomic_store_n(&g_sc_active[slot], 0u, __ATOMIC_SEQ_CST);
  __atomic_store_n(&t->head_and_mode, 0u, __ATOMIC_SEQ_CST);
  sc_task_wait_readers(t);
  if (t->initialized && t->head_id >= 0) {
    sc_filter_put_locked(t->head_id, freelist, nfree, max_free);
  }
  __atomic_store_n(&t->slot_seq, seq, __ATOMIC_RELEASE);
  t->head_id = -1;
  t->mode = L_SECCOMP_MODE_DISABLED;
  t->initialized = 1;
  t->filter_count = 0;
}

static struct lseccomp_task *sc_ensure_locked(struct process *p,
                                              struct lseccomp_free_item *fl,
                                              int *nf, int maxf) {
  int slot = sc_slot_of(p);
  if (slot < 0) return 0;
  uint32_t seq = process_slot_seq(slot);
  struct lseccomp_task *t = &g_sc_tasks[slot];
  if (!t->initialized || t->slot_seq != seq) {
    sc_task_clear_locked(t, slot, seq, fl, nf, maxf);
  }
  return t;
}

/* Is `cand_id` an ancestor of (or equal to) `head_id` in the filter chain? */
static int sc_is_ancestor_locked(int16_t cand_id, int16_t head_id) {
  if (cand_id < 0) return 1; /* NULL filter is ancestor of any chain */
  int16_t cur = head_id;
  for (int hops = 0; hops <= LINUX_SECCOMP_MAX_CHAIN && cur >= 0 &&
                     cur < LINUX_SECCOMP_MAX_FILTERS;
       hops++) {
    if (cur == cand_id) return 1;
    if (!g_sc_filters[cur].active) break;
    cur = g_sc_filters[cur].prev_id;
  }
  return 0;
}

/* ---- Lock-free fast check & status queries ------------------------------ */

int linux_seccomp_is_active(struct process *p) {
  int slot = sc_slot_of(p);
  if (slot < 0) return 0;
  return __atomic_load_n(&g_sc_active[slot], __ATOMIC_ACQUIRE) != 0;
}

int linux_seccomp_fast_allow(struct process *p, uint64_t nr) {
  int slot = sc_slot_of(p);
  if (slot < 0) return 1;
  if (__atomic_load_n(&g_sc_active[slot], __ATOMIC_ACQUIRE) == 0u) return 1;

  struct lseccomp_task *t = &g_sc_tasks[slot];
  uint32_t cur_seq = process_slot_seq(slot);
  int allowed = 0;

  kernel_preempt_disable();
  __atomic_add_fetch(&t->readers, 1u, __ATOMIC_SEQ_CST);
  if (__atomic_load_n(&t->slot_seq, __ATOMIC_ACQUIRE) == cur_seq) {
    uint32_t hm = __atomic_load_n(&t->head_and_mode, __ATOMIC_SEQ_CST);
    uint32_t mode = hm >> 16;
    if (mode == L_SECCOMP_MODE_DISABLED) {
      allowed = 1;
    } else if (mode == L_SECCOMP_MODE_STRICT) {
      allowed = lseccomp_strict_allowed(sc_host_arch(), (int32_t)nr);
    } else if (mode == L_SECCOMP_MODE_FILTER) {
      int16_t hid = (int16_t)((int32_t)(hm & 0xFFFFu) - 1);
      if (hid >= 0 && hid < LINUX_SECCOMP_MAX_FILTERS &&
          nr < L_SECCOMP_CACHE_SYSCALLS) {
        allowed = lseccomp_bitmap_test(g_sc_filters[hid].allow_bitmap, nr);
      }
    }
  }
  __atomic_sub_fetch(&t->readers, 1u, __ATOMIC_RELEASE);
  kernel_preempt_enable();
  return allowed;
}

int linux_seccomp_get_mode(struct process *p) {
  sc_init_once();
  int slot = sc_slot_of(p);
  if (slot < 0) return 0;
  struct lseccomp_free_item fl[LINUX_SECCOMP_MAX_CHAIN];
  int nf = 0;
  spinlock_acquire(&g_seccomp_lock);
  struct lseccomp_task *t =
      sc_ensure_locked(p, fl, &nf, LINUX_SECCOMP_MAX_CHAIN);
  int mode = t ? (int)t->mode : 0;
  spinlock_release(&g_seccomp_lock);
  sc_flush_freelist(fl, nf);
  return mode;
}

uint32_t linux_seccomp_get_filter_count(struct process *p) {
  sc_init_once();
  int slot = sc_slot_of(p);
  if (slot < 0) return 0;
  struct lseccomp_free_item fl[LINUX_SECCOMP_MAX_CHAIN];
  int nf = 0;
  spinlock_acquire(&g_seccomp_lock);
  struct lseccomp_task *t =
      sc_ensure_locked(p, fl, &nf, LINUX_SECCOMP_MAX_CHAIN);
  uint32_t cnt = t ? (uint32_t)t->filter_count : 0u;
  spinlock_release(&g_seccomp_lock);
  sc_flush_freelist(fl, nf);
  return cnt;
}

/* ---- Lifecycle hooks ---------------------------------------------------- */

void linux_seccomp_slot_reset(struct process *p) {
  sc_init_once();
  int slot = sc_slot_of(p);
  if (slot < 0) return;
  uint32_t seq = process_slot_seq(slot);
  struct lseccomp_free_item fl[LINUX_SECCOMP_MAX_CHAIN];
  int nf = 0;
  spinlock_acquire(&g_seccomp_lock);
  sc_task_clear_locked(&g_sc_tasks[slot], slot, seq, fl, &nf,
                       LINUX_SECCOMP_MAX_CHAIN);
  spinlock_release(&g_seccomp_lock);
  sc_flush_freelist(fl, nf);
}

static void sc_inherit(struct process *parent, struct process *child) {
  sc_init_once();
  int ps = sc_slot_of(parent);
  int cs = sc_slot_of(child);
  if (ps < 0 || cs < 0) return;
  uint32_t cseq = process_slot_seq(cs);
  struct lseccomp_free_item fl[LINUX_SECCOMP_MAX_CHAIN];
  int nf = 0;
  spinlock_acquire(&g_seccomp_lock);
  struct lseccomp_task *pt =
      sc_ensure_locked(parent, fl, &nf, LINUX_SECCOMP_MAX_CHAIN);
  struct lseccomp_task *ct = &g_sc_tasks[cs];
  if (ct->initialized && ct->head_id >= 0) {
    __atomic_store_n(&g_sc_active[cs], 0u, __ATOMIC_SEQ_CST);
    __atomic_store_n(&ct->head_and_mode, 0u, __ATOMIC_SEQ_CST);
    sc_task_wait_readers(ct);
    sc_filter_put_locked(ct->head_id, fl, &nf, LINUX_SECCOMP_MAX_CHAIN);
  }
  __atomic_store_n(&ct->slot_seq, cseq, __ATOMIC_RELEASE);
  ct->initialized = 1;
  if (pt && pt->mode != L_SECCOMP_MODE_DISABLED) {
    ct->mode = pt->mode;
    ct->head_id = pt->head_id;
    ct->filter_count = pt->filter_count;
    if (ct->head_id >= 0 && ct->head_id < LINUX_SECCOMP_MAX_FILTERS &&
        g_sc_filters[ct->head_id].active) {
      g_sc_filters[ct->head_id].refcount++;
    }
  } else {
    ct->mode = L_SECCOMP_MODE_DISABLED;
    ct->head_id = -1;
    ct->filter_count = 0;
  }
  sc_publish_task_locked(ct, cs);
  spinlock_release(&g_seccomp_lock);
  sc_flush_freelist(fl, nf);
}

void linux_seccomp_on_clone(struct process *creator, struct process *thr) {
  sc_inherit(creator, thr);
}

void linux_seccomp_on_fork(struct process *parent, struct process *child) {
  sc_inherit(parent, child);
}

void linux_seccomp_on_exec(struct process *old_cur, struct process *leader) {
  /* Seccomp filters MUST persist across execve; if a secondary thread called
     execve and became the leader, preserve its filter chain on leader. */
  if (old_cur && leader && old_cur != leader) {
    sc_inherit(old_cur, leader);
  }
}

void linux_seccomp_on_exit(struct process *p) {
  sc_init_once();
  int slot = sc_slot_of(p);
  if (slot < 0) return;
  uint32_t seq = process_slot_seq(slot);
  struct lseccomp_free_item fl[LINUX_SECCOMP_MAX_CHAIN];
  int nf = 0;
  spinlock_acquire(&g_seccomp_lock);
  if (g_sc_tasks[slot].initialized && g_sc_tasks[slot].slot_seq == seq) {
    sc_task_clear_locked(&g_sc_tasks[slot], slot, seq, fl, &nf,
                         LINUX_SECCOMP_MAX_CHAIN);
  }
  spinlock_release(&g_seccomp_lock);
  sc_flush_freelist(fl, nf);
}

/* ---- Core installation logic (shared by syscall, prctl, and EL1 tests) -- */

int linux_seccomp_set_strict_kernel(struct process *p) {
  sc_init_once();
  if (!p) return -EINVAL;
  int slot = sc_slot_of(p);
  if (slot < 0) return -EINVAL;
  struct lseccomp_free_item fl[LINUX_SECCOMP_MAX_CHAIN];
  int nf = 0;
  int rc = 0;
  spinlock_acquire(&g_seccomp_lock);
  struct lseccomp_task *t =
      sc_ensure_locked(p, fl, &nf, LINUX_SECCOMP_MAX_CHAIN);
  if (!t) {
    rc = -EINVAL;
  } else if (t->mode != L_SECCOMP_MODE_DISABLED &&
             t->mode != L_SECCOMP_MODE_STRICT) {
    rc = -EINVAL;
  } else {
    t->mode = L_SECCOMP_MODE_STRICT;
    sc_publish_task_locked(t, slot);
    rc = 0;
  }
  spinlock_release(&g_seccomp_lock);
  sc_flush_freelist(fl, nf);
  return rc;
}

int linux_seccomp_install_kernel_filter(struct process *p,
                                        const struct l_sock_filter *insns,
                                        uint32_t len, uint32_t flags) {
  sc_init_once();
  if (!p) return -EINVAL;
  int slot = sc_slot_of(p);
  if (slot < 0) return -EINVAL;

  uint32_t supported_flags =
      L_SECCOMP_FILTER_FLAG_TSYNC | L_SECCOMP_FILTER_FLAG_LOG |
      L_SECCOMP_FILTER_FLAG_SPEC_ALLOW | L_SECCOMP_FILTER_FLAG_TSYNC_ESRCH;
  if (flags & ~supported_flags) return -EINVAL;
  if ((flags & L_SECCOMP_FILTER_FLAG_TSYNC_ESRCH) &&
      !(flags & L_SECCOMP_FILTER_FLAG_TSYNC))
    return -EINVAL;

  if (!insns || len == 0 || len > L_BPF_MAXINSNS) return -EINVAL;

  /* Privilege gate: no_new_privs OR CAP_SYS_ADMIN in caller's userns. */
  if (!linux_cred_has_no_new_privs(p) &&
      !linux_cred_capable(p, L_CAP_SYS_ADMIN)) {
    return -EACCES;
  }

  /* Verify cBPF program strictly BEFORE allocating frames or mutating state. */
  int vrc = lseccomp_verify_bpf(insns, len);
  if (vrc != 0) return vrc;

  /* Allocate contiguous frame buffer outside g_seccomp_lock! */
  uint32_t bytes = len * (uint32_t)sizeof(struct l_sock_filter);
  uint32_t pages = (bytes + 4095u) / 4096u;
  if (pages == 0) pages = 1;
  uint64_t phys = frame_alloc_contig((int)pages);
  if (!phys) return -ENOMEM;
  struct l_sock_filter *buf = (struct l_sock_filter *)phys_to_virt(phys);
  const uint8_t *src = (const uint8_t *)insns;
  uint8_t *dst = (uint8_t *)buf;
  for (uint32_t i = 0; i < bytes; i++) dst[i] = src[i];

  /* Precompute this filter's SECCOMP_CACHE_NR_ONLY allow bitmap OUTSIDE
   * g_seccomp_lock so install never extends lock hold time. */
  uint64_t local_bmp[L_SECCOMP_CACHE_WORDS];
  lseccomp_build_allow_bitmap(buf, len, sc_host_arch(), local_bmp);

  struct process *grp = process_group(p);
  int gpid = grp ? grp->pid : p->pid;
  int want_tsync = (flags & L_SECCOMP_FILTER_FLAG_TSYNC) != 0;
  int want_esrch = (flags & L_SECCOMP_FILTER_FLAG_TSYNC_ESRCH) != 0;
  int caller_nnp = linux_cred_has_no_new_privs(p);

  struct lseccomp_free_item fl[LINUX_SECCOMP_MAX_CHAIN];
  int nf = 0;
  int rc = 0;
  struct process *bad_sib = 0;

  spinlock_acquire(&g_seccomp_lock);
  struct lseccomp_task *t =
      sc_ensure_locked(p, fl, &nf, LINUX_SECCOMP_MAX_CHAIN);
  if (!t) {
    rc = -EINVAL;
    goto fail_locked;
  }
  if (t->mode == L_SECCOMP_MODE_STRICT) {
    rc = -EINVAL;
    goto fail_locked;
  }
  if (t->filter_count >= LINUX_SECCOMP_MAX_CHAIN) {
    rc = -ENOMEM;
    goto fail_locked;
  }
  uint32_t prev_cost = (t->head_id >= 0 && t->head_id < LINUX_SECCOMP_MAX_FILTERS &&
                        g_sc_filters[t->head_id].active)
                           ? g_sc_filters[t->head_id].chain_cost
                           : 0u;
  uint32_t new_cost = prev_cost + len + L_SECCOMP_FILTER_PENALTY;
  if (new_cost > L_SECCOMP_MAX_CHAIN_INSNS) {
    rc = -ENOMEM;
    goto fail_locked;
  }

  /* TSYNC preflight: scan all 1..MAX_PROCESSES-1 directly under g_seccomp_lock
     (process_get_pcb is lock-free!) so we never miss >64 threads, never miss
     concurrently-cloned siblings, and never touch a recycled slot. */
  if (want_tsync) {
    for (int i = 1; i < MAX_PROCESSES; i++) {
      struct process *m = process_get_pcb(i);
      if (!m || m == p) continue;
      if (m->state == PROC_STATE_FREE || m->state == PROC_STATE_EXITED ||
          m->state == PROC_STATE_THREAD_DONE)
        continue;
      if (m->tgid != gpid && m->pid != gpid) continue;
      struct lseccomp_task *st =
          sc_ensure_locked(m, fl, &nf, LINUX_SECCOMP_MAX_CHAIN);
      if (!st) continue;
      if (st->mode == L_SECCOMP_MODE_STRICT ||
          !sc_is_ancestor_locked(st->head_id, t->head_id)) {
        bad_sib = m;
        rc = want_esrch ? -ESRCH : 1; /* positive tid filled after unlock */
        goto fail_locked;
      }
    }
  }

  /* Allocate a free filter node slot. */
  int nid = -1;
  for (int i = 0; i < LINUX_SECCOMP_MAX_FILTERS; i++) {
    if (!g_sc_filters[i].active) {
      nid = i;
      break;
    }
  }
  if (nid < 0) {
    rc = -ENOMEM;
    goto fail_locked;
  }

  g_sc_filters[nid].active = 1;
  g_sc_filters[nid].log_flag = (flags & L_SECCOMP_FILTER_FLAG_LOG) ? 1u : 0u;
  g_sc_filters[nid].len = (uint16_t)len;
  g_sc_filters[nid].prev_id = t->head_id;
  g_sc_filters[nid].pages = (uint16_t)pages;
  g_sc_filters[nid].refcount = 1; /* caller's new ref */
  g_sc_filters[nid].chain_cost = new_cost;
  g_sc_filters[nid].insns = buf;
  if (t->head_id >= 0 && t->head_id < LINUX_SECCOMP_MAX_FILTERS &&
      g_sc_filters[t->head_id].active) {
    for (uint32_t w = 0; w < L_SECCOMP_CACHE_WORDS; w++) {
      g_sc_filters[nid].allow_bitmap[w] =
          local_bmp[w] & g_sc_filters[t->head_id].allow_bitmap[w];
    }
  } else {
    for (uint32_t w = 0; w < L_SECCOMP_CACHE_WORDS; w++) {
      g_sc_filters[nid].allow_bitmap[w] = local_bmp[w];
    }
  }
  /* Note: caller transfers its existing reference on old head_id into
     g_sc_filters[nid].prev_id, so old head_id's refcount stays balanced! */

  t->head_id = (int16_t)nid;
  t->mode = L_SECCOMP_MODE_FILTER;
  t->filter_count++;
  sc_publish_task_locked(t, slot);

  /* Commit TSYNC across all sibling threads atomically under g_seccomp_lock.
     Also propagate no_new_privs under g_cred_lock (rank 66 > seccomp 62) with
     slot_seq validation so recycled slots can never be touched. */
  if (want_tsync) {
    for (int i = 1; i < MAX_PROCESSES; i++) {
      struct process *m = process_get_pcb(i);
      if (!m || m == p) continue;
      if (m->state == PROC_STATE_FREE || m->state == PROC_STATE_EXITED ||
          m->state == PROC_STATE_THREAD_DONE)
        continue;
      if (m->tgid != gpid && m->pid != gpid) continue;
      uint32_t sseq = process_slot_seq(i);
      struct lseccomp_task *st =
          sc_ensure_locked(m, fl, &nf, LINUX_SECCOMP_MAX_CHAIN);
      if (!st) continue;
      int16_t old_head = st->head_id;
      st->head_id = (int16_t)nid;
      st->mode = L_SECCOMP_MODE_FILTER;
      st->filter_count = t->filter_count;
      g_sc_filters[nid].refcount++;
      /* Publish new head BEFORE putting old_head; old_head is a verified
       * ancestor of nid so its refcount stays >= 1 for as long as st lives. */
      sc_publish_task_locked(st, i);
      if (old_head >= 0) {
        sc_filter_put_locked(old_head, fl, &nf, LINUX_SECCOMP_MAX_CHAIN);
      }
      if (caller_nnp) {
        linux_cred_set_no_new_privs_if_seq(m, sseq);
      }
    }
  }

  spinlock_release(&g_seccomp_lock);
  sc_flush_freelist(fl, nf);
  return 0;

fail_locked:
  spinlock_release(&g_seccomp_lock);
  sc_free_pages(buf, pages);
  sc_flush_freelist(fl, nf);
  if (bad_sib && !want_esrch) {
    int vtid = linux_ns_vpid_in_caller(p, bad_sib);
    return vtid > 0 ? vtid : bad_sib->pid;
  }
  return rc;
}

/* ---- Syscall-time evaluation & action enforcement ----------------------- */

#if defined(__x86_64__) || defined(__aarch64__)
extern int linux_compat_deliver_sigsys(struct process *cur,
                                       struct trap_frame *tf,
                                       uint64_t call_addr, int32_t syscall_nr,
                                       uint32_t arch, uint32_t trap_errno);
extern void process_kill_group_sig(struct process *p, int sig);
extern void process_thread_exit(struct trap_frame *tf, uint64_t retval);
extern void schedule(struct trap_frame *tf, int voluntary);

static void sc_log_action(struct process *p, uint64_t nr, uint32_t action) {
  static int log_rows;
  if (log_rows >= 32) return;
  log_rows++;
  struct kline kl;
  kl_init(&kl);
  kl_s(&kl, "[SECCOMP] pid=");
  kl_i(&kl, p ? p->pid : -1);
  kl_s(&kl, " nr=");
  kl_i(&kl, (long)nr);
  kl_s(&kl, " action=0x");
  kl_hex(&kl, (unsigned long)action);
  kl_c(&kl, '\n');
  kl_emit(&kl);
}
#endif

int linux_seccomp_check(struct process *p, struct trap_frame *tf, uint64_t nr) {
#if defined(__x86_64__) || defined(__aarch64__)
  if (!p || !tf || !(p->abi_flags & PROC_FLAG_LINUX_ABI)) return 0;
  /* Never filter HobbyOS's internal synthetic vfork wait syscall. */
  if (nr == 0x7F00ULL && p->vfork_ret > 0) return 0;
  if (!linux_seccomp_is_active(p)) return 0;

  sc_init_once();
  int slot = sc_slot_of(p);
  if (slot < 0) return 0;

  struct lseccomp_task *t = &g_sc_tasks[slot];
  uint32_t cur_seq = process_slot_seq(slot);
  int mode = L_SECCOMP_MODE_DISABLED;
  uint32_t result = L_SECCOMP_RET_ALLOW;
  int should_log = 0;
  int seq_mismatch = 0;
  struct l_seccomp_data sd;
  sd.nr = (int32_t)nr;
  sd.arch = sc_host_arch();
  sd.instruction_pointer = tf->elr;

  /* Lock-free hot path: pin this task slot with t->readers (preemption off)
   * so filter nodes remain immutable and live across concurrent TSYNC or
   * remote SIGKILL, with ZERO global g_seccomp_lock contention across CPUs. */
  kernel_preempt_disable();
  __atomic_add_fetch(&t->readers, 1u, __ATOMIC_SEQ_CST);
  if (__atomic_load_n(&t->slot_seq, __ATOMIC_ACQUIRE) != cur_seq) {
    seq_mismatch = 1;
  } else {
    uint32_t hm = __atomic_load_n(&t->head_and_mode, __ATOMIC_SEQ_CST);
    mode = (int)(hm >> 16);
    if (mode == L_SECCOMP_MODE_STRICT) {
      if (!lseccomp_strict_allowed(sd.arch, sd.nr)) {
        result = L_SECCOMP_RET_KILL_PROCESS;
      }
    } else if (mode == L_SECCOMP_MODE_FILTER) {
      int16_t hid = (int16_t)((int32_t)(hm & 0xFFFFu) - 1);
      if (hid >= 0 && hid < LINUX_SECCOMP_MAX_FILTERS) {
        /* O(1) SECCOMP_CACHE_NR_ONLY fast path: skip arg unpacking & cBPF! */
        if (nr < L_SECCOMP_CACHE_SYSCALLS &&
            lseccomp_bitmap_test(g_sc_filters[hid].allow_bitmap, nr)) {
          __atomic_sub_fetch(&t->readers, 1u, __ATOMIC_RELEASE);
          kernel_preempt_enable();
          return 0;
        }
        sd.args[0] = l_arg(tf, 0);
        sd.args[1] = l_arg(tf, 1);
        sd.args[2] = l_arg(tf, 2);
        sd.args[3] = l_arg(tf, 3);
        sd.args[4] = l_arg(tf, 4);
        sd.args[5] = l_arg(tf, 5);
        uint32_t w[16];
        sc_pack_data_words(&sd, w);

        /* Walk newest -> oldest lock-free: first filter sets best; older
           filter only overrides if strictly higher severity (lower rank). */
        int16_t cur_id = hid;
        int first = 1;
        for (int hops = 0; hops < LINUX_SECCOMP_MAX_CHAIN && cur_id >= 0 &&
                           cur_id < LINUX_SECCOMP_MAX_FILTERS;
             hops++) {
          const struct lseccomp_filter_node *fn = &g_sc_filters[cur_id];
          if (!fn->active || !fn->insns) break;
          uint32_t r = lseccomp_run_bpf_words(fn->insns, fn->len, w, 0);
          if (first) {
            result = r;
            should_log = (fn->log_flag != 0);
            first = 0;
          } else if (lseccomp_action_rank(r) < lseccomp_action_rank(result)) {
            result = r;
            should_log = (fn->log_flag != 0);
          }
          cur_id = fn->prev_id;
        }
      }
    }
  }
  __atomic_sub_fetch(&t->readers, 1u, __ATOMIC_RELEASE);
  kernel_preempt_enable();

  if (seq_mismatch) {
    /* Recycled PID slot that skipped on_exit: lazily clear under lock. */
    struct lseccomp_free_item fl[LINUX_SECCOMP_MAX_CHAIN];
    int nf = 0;
    spinlock_acquire(&g_seccomp_lock);
    (void)sc_ensure_locked(p, fl, &nf, LINUX_SECCOMP_MAX_CHAIN);
    spinlock_release(&g_seccomp_lock);
    sc_flush_freelist(fl, nf);
    return 0;
  }

  if (mode == L_SECCOMP_MODE_DISABLED) return 0;

  /* Strict mode violation: kill with SIGKILL (exact Linux semantics). */
  if (mode == L_SECCOMP_MODE_STRICT) {
    if (result == L_SECCOMP_RET_ALLOW) return 0;
    struct process *grp = process_group(p);
    sc_log_action(p, nr, L_SECCOMP_RET_KILL_PROCESS);
    linux_ns_on_exit(grp);
    linux_seccomp_on_exit(grp);
    process_kill_group_sig(grp, HO_SIGKILL);
    schedule(tf, 0);
    return 1;
  }

  uint32_t action = result & L_SECCOMP_RET_ACTION_FULL;
  uint32_t data = result & L_SECCOMP_RET_DATA;

  if (action == L_SECCOMP_RET_ALLOW) return 0;

  if (action == L_SECCOMP_RET_LOG) {
    sc_log_action(p, nr, result);
    return 0;
  }

  if (should_log) sc_log_action(p, nr, result);

  if (action == L_SECCOMP_RET_ERRNO) {
    uint32_t err = data > 4095u ? 4095u : data;
    tf->regs[0] = (err == 0u) ? 0ULL : (uint64_t)(int64_t)(-(int64_t)err);
    return 1;
  }

  if (action == L_SECCOMP_RET_TRACE) {
    /* No ptrace tracer attached -> Linux returns -ENOSYS. */
    tf->regs[0] = (uint64_t)(int64_t)-ENOSYS;
    return 1;
  }

  if (action == L_SECCOMP_RET_TRAP) {
    return linux_compat_deliver_sigsys(p, tf, sd.instruction_pointer, sd.nr,
                                       sd.arch, data);
  }

  if (action == L_SECCOMP_RET_KILL_THREAD) {
    struct process *grp = process_group(p);
    if (!grp || grp->live_threads <= 1) {
      linux_ns_on_exit(grp ? grp : p);
      linux_seccomp_on_exit(grp ? grp : p);
      process_kill_group_sig(grp ? grp : p, L_SIGSYS);
      schedule(tf, 0);
      return 1;
    }
    linux_seccomp_on_exit(p);
    process_thread_exit(tf, 0);
    return 1;
  }

  /* L_SECCOMP_RET_KILL_PROCESS or unknown action -> kill entire group SIGSYS. */
  {
    struct process *grp = process_group(p);
    linux_ns_on_exit(grp ? grp : p);
    linux_seccomp_on_exit(grp ? grp : p);
    process_kill_group_sig(grp ? grp : p, L_SIGSYS);
    schedule(tf, 0);
    return 1;
  }
#else
  (void)p;
  (void)tf;
  (void)nr;
  return 0;
#endif
}

/* ---- User-pointer wrapper for SET_MODE_FILTER (seccomp(2) & prctl) ------ */

#if defined(__x86_64__) || defined(__aarch64__)
static int l_seccomp_ret(struct trap_frame *tf, int64_t v) {
  tf->regs[0] = (uint64_t)v;
  return 1;
}

static int sc_set_mode_filter_user(struct process *p, uint32_t flags,
                                   uint64_t uargs) {
  /* Validate flags BEFORE dereferencing uargs (matches Linux seccomp(2)). */
  uint32_t supported_flags =
      L_SECCOMP_FILTER_FLAG_TSYNC | L_SECCOMP_FILTER_FLAG_LOG |
      L_SECCOMP_FILTER_FLAG_SPEC_ALLOW | L_SECCOMP_FILTER_FLAG_TSYNC_ESRCH;
  if (flags & ~supported_flags) return -EINVAL;
  if ((flags & L_SECCOMP_FILTER_FLAG_TSYNC_ESRCH) &&
      !(flags & L_SECCOMP_FILTER_FLAG_TSYNC))
    return -EINVAL;

  /* CRITICAL (Gate C0 Chrome probe): NULL filter pointer MUST return -EFAULT
     (NOT -EINVAL), even before no_new_privs is checked! */
  if (!uargs) return -EFAULT;

  struct l_sock_fprog fprog;
  if (l_copy_from_user(p, &fprog, uargs, sizeof(fprog)) != 0) return -EFAULT;
  if (fprog.len == 0 || fprog.len > L_BPF_MAXINSNS) return -EINVAL;
  if (!fprog.filter) return -EFAULT;

  uint32_t bytes = (uint32_t)fprog.len * (uint32_t)sizeof(struct l_sock_filter);
  uint32_t pages = (bytes + 4095u) / 4096u;
  if (pages == 0) pages = 1;
  uint64_t tphys = frame_alloc_contig((int)pages);
  if (!tphys) return -ENOMEM;
  struct l_sock_filter *tmp = (struct l_sock_filter *)phys_to_virt(tphys);

  int rc = l_copy_from_user(p, tmp, fprog.filter, bytes);
  if (rc != 0) {
    sc_free_pages(tmp, pages);
    return -EFAULT;
  }

  rc = linux_seccomp_install_kernel_filter(p, tmp, fprog.len, flags);
  sc_free_pages(tmp, pages);
  return rc;
}

int linux_seccomp_prctl(struct process *p, int op, uint64_t a2, uint64_t a3,
                        uint64_t a4, uint64_t a5, int64_t *ret_out) {
  (void)a4;
  (void)a5;
  if (op == L_PR_GET_SECCOMP) {
    *ret_out = (int64_t)linux_seccomp_get_mode(p);
    return 1;
  }
  if (op == L_PR_SET_SECCOMP) {
    if (a2 == L_SECCOMP_MODE_STRICT) {
      *ret_out = (int64_t)linux_seccomp_set_strict_kernel(p);
      return 1;
    }
    if (a2 == L_SECCOMP_MODE_FILTER) {
      *ret_out = (int64_t)sc_set_mode_filter_user(p, 0u, a3);
      return 1;
    }
    *ret_out = -EINVAL;
    return 1;
  }
  return 0;
}

static int l_seccomp_sys(struct process *p, struct trap_frame *tf) {
  sc_init_once();
  if (!p) return l_seccomp_ret(tf, -EINVAL);

  uint32_t op = (uint32_t)l_arg(tf, 0);
  uint32_t flags = (uint32_t)l_arg(tf, 1);
  uint64_t uargs = l_arg(tf, 2);

  switch (op) {
  case L_SECCOMP_SET_MODE_STRICT:
    if (flags != 0 || uargs != 0) return l_seccomp_ret(tf, -EINVAL);
    return l_seccomp_ret(tf, linux_seccomp_set_strict_kernel(p));

  case L_SECCOMP_SET_MODE_FILTER:
    return l_seccomp_ret(tf, sc_set_mode_filter_user(p, flags, uargs));

  case L_SECCOMP_GET_ACTION_AVAIL: {
    if (flags != 0) return l_seccomp_ret(tf, -EINVAL);
    if (!uargs) return l_seccomp_ret(tf, -EFAULT);
    uint32_t action = 0;
    if (l_copy_from_user(p, &action, uargs, sizeof(action)) != 0)
      return l_seccomp_ret(tf, -EFAULT);
    return l_seccomp_ret(tf, lseccomp_action_avail(action));
  }

  default:
    return l_seccomp_ret(tf, -EINVAL);
  }
}

const struct l_sysent l_tab_seccomp[] = {
    {L_SYS_seccomp, l_seccomp_sys, "seccomp"},
    L_SYSENT_END,
};

#else /* !__x86_64__ */
int linux_seccomp_prctl(struct process *p, int op, uint64_t a2, uint64_t a3,
                        uint64_t a4, uint64_t a5, int64_t *ret_out) {
  (void)p; (void)op; (void)a2; (void)a3; (void)a4; (void)a5; (void)ret_out;
  return 0;
}
#endif /* __x86_64__ */
#endif /* !HOST_TEST */
