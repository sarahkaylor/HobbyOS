/*
 * src/include/linux_compat_seccomp.h — Layer-2 Linux Security Sandbox (Gate C6c):
 * Classic BPF (cBPF) verifier + interpreter, seccomp(2) / prctl(PR_*_SECCOMP),
 * filter chains with fork/clone/exec inheritance & TSYNC, and SECCOMP_RET_TRAP
 * SIGSYS delivery.
 *
 * Dual-compilable: pure cBPF verifier/interpreter & precedence logic compiles
 * under -DHOST_TEST on macOS/Linux hosts; kernel syscall/task layer compiles
 * for HobbyOS x86_64 and ARM64.
 */
#ifndef HOBBYOS_LINUX_COMPAT_SECCOMP_H
#define HOBBYOS_LINUX_COMPAT_SECCOMP_H

#include <stdint.h>

/* ---- Linux UAPI Seccomp constants (verified against Linux 6.12 headers) ---- */

#define L_SECCOMP_MODE_DISABLED 0
#define L_SECCOMP_MODE_STRICT   1
#define L_SECCOMP_MODE_FILTER   2

#define L_SECCOMP_SET_MODE_STRICT  0u
#define L_SECCOMP_SET_MODE_FILTER  1u
#define L_SECCOMP_GET_ACTION_AVAIL 2u
#define L_SECCOMP_GET_NOTIF_SIZES  3u

#define L_SECCOMP_FILTER_FLAG_TSYNC       (1u << 0) /* 0x01 */
#define L_SECCOMP_FILTER_FLAG_LOG         (1u << 1) /* 0x02 */
#define L_SECCOMP_FILTER_FLAG_SPEC_ALLOW  (1u << 2) /* 0x04 */
#define L_SECCOMP_FILTER_FLAG_NEW_LISTENER (1u << 3) /* 0x08 */
#define L_SECCOMP_FILTER_FLAG_TSYNC_ESRCH (1u << 4) /* 0x10 */

#define L_SECCOMP_RET_KILL_PROCESS 0x80000000u
#define L_SECCOMP_RET_KILL_THREAD  0x00000000u
#define L_SECCOMP_RET_KILL         L_SECCOMP_RET_KILL_THREAD
#define L_SECCOMP_RET_TRAP         0x00030000u
#define L_SECCOMP_RET_ERRNO        0x00050000u
#define L_SECCOMP_RET_USER_NOTIF   0x7fc00000u
#define L_SECCOMP_RET_TRACE        0x7ff00000u
#define L_SECCOMP_RET_LOG          0x7ffc0000u
#define L_SECCOMP_RET_ALLOW        0x7fff0000u
#define L_SECCOMP_RET_ACTION_FULL  0xffff0000u
#define L_SECCOMP_RET_ACTION       0x7fff0000u
#define L_SECCOMP_RET_DATA         0x0000ffffu

#ifndef L_AUDIT_ARCH_X86_64
#define L_AUDIT_ARCH_X86_64  0xC000003Eu
#endif
#ifndef L_AUDIT_ARCH_AARCH64
#define L_AUDIT_ARCH_AARCH64 0xC00000B7u
#endif

/* ---- Classic BPF (cBPF) opcodes (Linux <linux/bpf_common.h> & filter.h) ---- */

#define L_BPF_CLASS(code) ((code) & 0x07u)
#define L_BPF_LD   0x00u
#define L_BPF_LDX  0x01u
#define L_BPF_ST   0x02u
#define L_BPF_STX  0x03u
#define L_BPF_ALU  0x04u
#define L_BPF_JMP  0x05u
#define L_BPF_RET  0x06u
#define L_BPF_MISC 0x07u

#define L_BPF_SIZE(code) ((code) & 0x18u)
#define L_BPF_W 0x00u
#define L_BPF_H 0x08u
#define L_BPF_B 0x10u

#define L_BPF_MODE(code) ((code) & 0xe0u)
#define L_BPF_IMM 0x00u
#define L_BPF_ABS 0x20u
#define L_BPF_IND 0x40u
#define L_BPF_MEM 0x60u
#define L_BPF_LEN 0x80u
#define L_BPF_MSH 0xa0u

#define L_BPF_OP(code) ((code) & 0xf0u)
#define L_BPF_ADD  0x00u
#define L_BPF_SUB  0x10u
#define L_BPF_MUL  0x20u
#define L_BPF_DIV  0x30u
#define L_BPF_OR   0x40u
#define L_BPF_AND  0x50u
#define L_BPF_LSH  0x60u
#define L_BPF_RSH  0x70u
#define L_BPF_NEG  0x80u
#define L_BPF_MOD  0x90u
#define L_BPF_XOR  0xa0u

#define L_BPF_JA   0x00u
#define L_BPF_JEQ  0x10u
#define L_BPF_JGT  0x20u
#define L_BPF_JGE  0x30u
#define L_BPF_JSET 0x40u

#define L_BPF_SRC(code) ((code) & 0x08u)
#define L_BPF_K 0x00u
#define L_BPF_X 0x08u

#define L_BPF_RVAL(code) ((code) & 0x18u)
#define L_BPF_A 0x10u

#define L_BPF_MISCOP(code) ((code) & 0xf8u)
#define L_BPF_TAX 0x00u
#define L_BPF_TXA 0x80u

#define L_BPF_MAXINSNS           4096u
#define L_BPF_MEMWORDS           16u
#define L_SECCOMP_MAX_CHAIN_INSNS 32768u
#define L_SECCOMP_FILTER_PENALTY 4u
#define L_SECCOMP_CACHE_SYSCALLS 512u
#define L_SECCOMP_CACHE_WORDS    (L_SECCOMP_CACHE_SYSCALLS / 64u)

/* ---- Linux ABI structures ---- */

struct l_sock_filter {
  uint16_t code;
  uint8_t jt;
  uint8_t jf;
  uint32_t k;
};

struct l_sock_fprog {
  uint16_t len;
  uint16_t pad[3];
  uint64_t filter;
};

struct l_seccomp_data {
  int32_t nr;
  uint32_t arch;
  uint64_t instruction_pointer;
  uint64_t args[6];
};

typedef char l_sock_filter_sz_chk[sizeof(struct l_sock_filter) == 8 ? 1 : -1];
typedef char l_sock_fprog_sz_chk[sizeof(struct l_sock_fprog) == 16 ? 1 : -1];
typedef char l_seccomp_data_sz_chk[sizeof(struct l_seccomp_data) == 64 ? 1 : -1];

/* ---- Pure cBPF verifier/interpreter API (host-testable + kernel) ---- */

int lseccomp_verify_bpf(const struct l_sock_filter *insns, uint32_t len);
uint32_t lseccomp_run_bpf(const struct l_sock_filter *insns, uint32_t len,
                          const struct l_seccomp_data *sd);
int lseccomp_action_rank(uint32_t action);
uint32_t lseccomp_combine_actions(uint32_t older_best, uint32_t newer_res);
int lseccomp_strict_allowed(uint32_t arch, int32_t nr);
int lseccomp_action_avail(uint32_t action);

/* Build a provably-exact SECCOMP_CACHE_NR_ONLY allow bitmap for syscalls
 * 0..L_SECCOMP_CACHE_SYSCALLS-1 on `arch`.  Bit `nr` is set ONLY when the
 * verified filter unconditionally returns SECCOMP_RET_ALLOW for (arch, nr)
 * without ever loading instruction_pointer or args[0..5] (offsets >= 8). */
void lseccomp_build_allow_bitmap(const struct l_sock_filter *insns,
                                 uint32_t len, uint32_t arch,
                                 uint64_t out_bitmap[L_SECCOMP_CACHE_WORDS]);

static inline int lseccomp_bitmap_test(
    const uint64_t bitmap[L_SECCOMP_CACHE_WORDS], uint64_t nr) {
  if (nr >= L_SECCOMP_CACHE_SYSCALLS) return 0;
  return (bitmap[nr >> 6] & (1ULL << (nr & 63u))) != 0ULL;
}

/* Host-testable filter chain helper (evaluates array ordered oldest..newest). */
struct lseccomp_prog_view {
  const struct l_sock_filter *insns;
  uint32_t len;
  uint8_t log_flag;
};
uint32_t lseccomp_eval_chain(const struct lseccomp_prog_view *progs,
                             uint32_t count, const struct l_seccomp_data *sd);

/* ---- Kernel integration hooks ---- */
#ifndef HOST_TEST
struct process;
struct trap_frame;

/* Lock-free fast check used at top-of-syscall fast paths & dispatch. */
int linux_seccomp_is_active(struct process *p);

/* Lock-free O(1) check: returns 1 iff `nr` is provably allowed without
 * inspecting arguments/IP (seccomp disabled, strict-mode allowlist, or
 * SECCOMP_CACHE_NR_ONLY bitmap hit across the entire stacked filter chain). */
int linux_seccomp_fast_allow(struct process *p, uint64_t nr);

/* Pre-dispatch enforcement hook.  Returns 0 to allow syscall execution, or 1
   if the syscall was intercepted (errno set, SIGSYS planted, or killed). */
int linux_seccomp_check(struct process *p, struct trap_frame *tf, uint64_t nr);

/* prctl(PR_GET_SECCOMP / PR_SET_SECCOMP) hook.  Returns 1 if handled. */
int linux_seccomp_prctl(struct process *p, int op, uint64_t a2, uint64_t a3,
                        uint64_t a4, uint64_t a5, int64_t *ret_out);

/* Query helpers for /proc/self/status. */
int linux_seccomp_get_mode(struct process *p);
uint32_t linux_seccomp_get_filter_count(struct process *p);

/* Lifecycle hooks. */
void linux_seccomp_slot_reset(struct process *p);
void linux_seccomp_on_clone(struct process *creator, struct process *thr);
void linux_seccomp_on_fork(struct process *parent, struct process *child);
void linux_seccomp_on_exec(struct process *old_cur, struct process *leader);
void linux_seccomp_on_exit(struct process *p);

/* Kernel-side test/helper API for attaching a filter directly in EL1 tests. */
int linux_seccomp_install_kernel_filter(struct process *p,
                                        const struct l_sock_filter *insns,
                                        uint32_t len, uint32_t flags);
int linux_seccomp_set_strict_kernel(struct process *p);
#endif /* !HOST_TEST */

#endif /* HOBBYOS_LINUX_COMPAT_SECCOMP_H */
