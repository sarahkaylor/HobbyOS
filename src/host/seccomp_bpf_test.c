/*
 * src/host/seccomp_bpf_test.c — Host-side differential & negative security
 * test suite for Gate C6c (Seccomp-BPF verifier, interpreter, Chrome-scale
 * filter evaluation, filter-chain stacking precedence, and strict mode).
 *
 * Compiles the REAL kernel implementation unit:
 *   src/kernel/linux_compat_seccomp.c  (-DHOST_TEST)
 * directly on macOS and Linux hosts, and cross-checks all UAPI constants and
 * struct layouts against real <linux/seccomp.h> / <linux/filter.h> /
 * <linux/audit.h> when compiled on Linux!
 */

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "linux_compat_seccomp.h"

#ifdef __linux__
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#endif

static int g_pass = 0;
static int g_fail = 0;

#define CHECK(cond, msg)                                                       \
  do {                                                                         \
    if (cond) {                                                                \
      g_pass++;                                                                \
    } else {                                                                   \
      g_fail++;                                                                \
      fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));        \
    }                                                                          \
  } while (0)

#define CHECK_EQ(got, want, msg)                                               \
  do {                                                                         \
    unsigned long long _g = (unsigned long long)(got);                         \
    unsigned long long _w = (unsigned long long)(want);                        \
    if (_g == _w) {                                                            \
      g_pass++;                                                                \
    } else {                                                                   \
      g_fail++;                                                                \
      fprintf(stderr, "FAIL [%s:%d]: %s (got=0x%llx want=0x%llx)\n", __FILE__, \
              __LINE__, (msg), _g, _w);                                        \
    }                                                                          \
  } while (0)

#define INSN(code, jt, jf, k)                                                  \
  ((struct l_sock_filter){(uint16_t)(code), (uint8_t)(jt), (uint8_t)(jf),      \
                          (uint32_t)(k)})

static void test_uapi_abi_parity(void) {
  CHECK_EQ(sizeof(struct l_sock_filter), 8, "sizeof(l_sock_filter) == 8");
  CHECK_EQ(sizeof(struct l_sock_fprog), 16, "sizeof(l_sock_fprog) == 16");
  CHECK_EQ(sizeof(struct l_seccomp_data), 64, "sizeof(l_seccomp_data) == 64");
  CHECK_EQ(offsetof(struct l_seccomp_data, nr), 0, "seccomp_data.nr @ 0");
  CHECK_EQ(offsetof(struct l_seccomp_data, arch), 4, "seccomp_data.arch @ 4");
  CHECK_EQ(offsetof(struct l_seccomp_data, instruction_pointer), 8,
           "seccomp_data.ip @ 8");
  CHECK_EQ(offsetof(struct l_seccomp_data, args), 16, "seccomp_data.args @ 16");

#ifdef __linux__
  CHECK_EQ(sizeof(struct l_sock_filter), sizeof(struct sock_filter),
           "Linux diff: sock_filter size");
  CHECK_EQ(sizeof(struct l_sock_fprog), sizeof(struct sock_fprog),
           "Linux diff: sock_fprog size");
  CHECK_EQ(sizeof(struct l_seccomp_data), sizeof(struct seccomp_data),
           "Linux diff: seccomp_data size");
  CHECK_EQ(L_AUDIT_ARCH_X86_64, AUDIT_ARCH_X86_64, "Linux diff: AUDIT_ARCH_X86_64");
  CHECK_EQ(L_AUDIT_ARCH_AARCH64, AUDIT_ARCH_AARCH64, "Linux diff: AUDIT_ARCH_AARCH64");
  CHECK_EQ(L_SECCOMP_RET_KILL_PROCESS, SECCOMP_RET_KILL_PROCESS, "Linux diff: KILL_PROCESS");
  CHECK_EQ(L_SECCOMP_RET_KILL_THREAD, SECCOMP_RET_KILL_THREAD, "Linux diff: KILL_THREAD");
  CHECK_EQ(L_SECCOMP_RET_TRAP, SECCOMP_RET_TRAP, "Linux diff: TRAP");
  CHECK_EQ(L_SECCOMP_RET_ERRNO, SECCOMP_RET_ERRNO, "Linux diff: ERRNO");
  CHECK_EQ(L_SECCOMP_RET_TRACE, SECCOMP_RET_TRACE, "Linux diff: TRACE");
  CHECK_EQ(L_SECCOMP_RET_LOG, SECCOMP_RET_LOG, "Linux diff: LOG");
  CHECK_EQ(L_SECCOMP_RET_ALLOW, SECCOMP_RET_ALLOW, "Linux diff: ALLOW");
  CHECK_EQ(L_SECCOMP_FILTER_FLAG_TSYNC, SECCOMP_FILTER_FLAG_TSYNC, "Linux diff: TSYNC");
  CHECK_EQ(L_SECCOMP_FILTER_FLAG_LOG, SECCOMP_FILTER_FLAG_LOG, "Linux diff: LOG flag");
  CHECK_EQ(L_SECCOMP_FILTER_FLAG_SPEC_ALLOW, SECCOMP_FILTER_FLAG_SPEC_ALLOW,
           "Linux diff: SPEC_ALLOW");
  CHECK_EQ(L_SECCOMP_FILTER_FLAG_TSYNC_ESRCH, SECCOMP_FILTER_FLAG_TSYNC_ESRCH,
           "Linux diff: TSYNC_ESRCH");
#endif
}

static void test_verifier_negative_rejections(void) {
  struct l_sock_filter ret_allow = INSN(L_BPF_RET | L_BPF_K, 0, 0, L_SECCOMP_RET_ALLOW);

  /* NULL / 0 / > 4096 insns */
  CHECK_EQ(lseccomp_verify_bpf(NULL, 1), -EINVAL, "NEG: NULL insns -> -EINVAL");
  CHECK_EQ(lseccomp_verify_bpf(&ret_allow, 0), -EINVAL, "NEG: 0 insns -> -EINVAL");
  static struct l_sock_filter too_big[L_BPF_MAXINSNS + 1];
  for (uint32_t i = 0; i < L_BPF_MAXINSNS; i++)
    too_big[i] = INSN(L_BPF_LD | L_BPF_IMM, 0, 0, 0);
  too_big[L_BPF_MAXINSNS] = ret_allow;
  CHECK_EQ(lseccomp_verify_bpf(too_big, L_BPF_MAXINSNS + 1), -EINVAL,
           "NEG: 4097 insns -> -EINVAL");
  /* Exactly 4096 insns MUST be accepted! */
  too_big[L_BPF_MAXINSNS - 1] = ret_allow;
  CHECK_EQ(lseccomp_verify_bpf(too_big, L_BPF_MAXINSNS), 0,
           "exact 4096 insns accepted");

  /* Missing final RET */
  struct l_sock_filter no_ret[] = {
      INSN(L_BPF_LD | L_BPF_IMM, 0, 0, 1),
  };
  CHECK_EQ(lseccomp_verify_bpf(no_ret, 1), -EINVAL, "NEG: missing final RET");

  /* Backward jump via 32-bit wrap-around in BPF_JA */
  struct l_sock_filter back_ja[] = {
      INSN(L_BPF_JMP | L_BPF_JA, 0, 0, 0xFFFFFFFFu),
      ret_allow,
  };
  CHECK_EQ(lseccomp_verify_bpf(back_ja, 2), -EINVAL,
           "NEG: BPF_JA 0xFFFFFFFF wrap-around backward jump");
  struct l_sock_filter back_ja2[] = {
      INSN(L_BPF_LD | L_BPF_IMM, 0, 0, 0),
      INSN(L_BPF_JMP | L_BPF_JA, 0, 0, 0xFFFFFFFEu),
      ret_allow,
  };
  CHECK_EQ(lseccomp_verify_bpf(back_ja2, 3), -EINVAL,
           "NEG: BPF_JA 0xFFFFFFFE backward jump");

  /* Out-of-bounds forward jumps */
  struct l_sock_filter oob_ja[] = {
      INSN(L_BPF_JMP | L_BPF_JA, 0, 0, 1),
      ret_allow,
  };
  CHECK_EQ(lseccomp_verify_bpf(oob_ja, 2), -EINVAL, "NEG: BPF_JA past end");

  struct l_sock_filter oob_jt[] = {
      INSN(L_BPF_JMP | L_BPF_JEQ | L_BPF_K, 1, 0, 0),
      ret_allow,
  };
  CHECK_EQ(lseccomp_verify_bpf(oob_jt, 2), -EINVAL, "NEG: JEQ jt past end");

  struct l_sock_filter oob_jf[] = {
      INSN(L_BPF_JMP | L_BPF_JEQ | L_BPF_K, 0, 1, 0),
      ret_allow,
  };
  CHECK_EQ(lseccomp_verify_bpf(oob_jf, 2), -EINVAL, "NEG: JEQ jf past end");

  /* Unaligned & out-of-bounds seccomp_data loads */
  uint32_t bad_offs[] = {1, 2, 3, 5, 62, 64, 68, 0xFFFFFFFCu};
  for (size_t i = 0; i < sizeof(bad_offs) / sizeof(bad_offs[0]); i++) {
    struct l_sock_filter bad_ld[] = {
        INSN(L_BPF_LD | L_BPF_W | L_BPF_ABS, 0, 0, bad_offs[i]),
        ret_allow,
    };
    CHECK_EQ(lseccomp_verify_bpf(bad_ld, 2), -EINVAL,
             "NEG: unaligned or OOB BPF_ABS offset");
  }

  /* Disallowed load widths/modes (BPF_H, BPF_B, BPF_IND, BPF_MSH) */
  uint16_t bad_codes[] = {
      L_BPF_LD | L_BPF_H | L_BPF_ABS,
      L_BPF_LD | L_BPF_B | L_BPF_ABS,
      L_BPF_LD | L_BPF_W | L_BPF_IND,
      L_BPF_LDX | L_BPF_B | L_BPF_MSH,
      L_BPF_RET | L_BPF_X,
      0xFFFFu,
  };
  for (size_t i = 0; i < sizeof(bad_codes) / sizeof(bad_codes[0]); i++) {
    struct l_sock_filter bad_op[] = {
        INSN(bad_codes[i], 0, 0, 0),
        ret_allow,
    };
    CHECK_EQ(lseccomp_verify_bpf(bad_op, 2), -EINVAL,
             "NEG: disallowed cBPF opcode rejected");
  }

  /* Out-of-bounds scratch memory index (>= 16) */
  uint16_t mem_ops[] = {L_BPF_LD | L_BPF_MEM, L_BPF_LDX | L_BPF_MEM,
                        L_BPF_ST, L_BPF_STX};
  for (size_t i = 0; i < sizeof(mem_ops) / sizeof(mem_ops[0]); i++) {
    struct l_sock_filter bad_mem[] = {
        INSN(mem_ops[i], 0, 0, 16),
        ret_allow,
    };
    CHECK_EQ(lseccomp_verify_bpf(bad_mem, 2), -EINVAL,
             "NEG: scratch mem index 16 rejected");
  }

  /* Compile-time divide/modulo by zero literal */
  struct l_sock_filter div0[] = {
      INSN(L_BPF_ALU | L_BPF_DIV | L_BPF_K, 0, 0, 0),
      ret_allow,
  };
  struct l_sock_filter mod0[] = {
      INSN(L_BPF_ALU | L_BPF_MOD | L_BPF_K, 0, 0, 0),
      ret_allow,
  };
  CHECK_EQ(lseccomp_verify_bpf(div0, 2), -EINVAL, "NEG: DIV|K k=0 rejected");
  CHECK_EQ(lseccomp_verify_bpf(mod0, 2), -EINVAL, "NEG: MOD|K k=0 rejected");
}

static void test_interpreter_full_isa_and_div0_safety(void) {
  struct l_seccomp_data sd;
  memset(&sd, 0, sizeof(sd));
  sd.nr = 257; /* openat */
  sd.arch = L_AUDIT_ARCH_X86_64;
  sd.instruction_pointer = 0x00007f123456789aULL;
  sd.args[0] = 0xffffffffffffff9cULL; /* AT_FDCWD (-100) */
  sd.args[1] = 0x0000555511223344ULL;
  sd.args[2] = 0x0000000000080002ULL; /* O_RDWR | O_CLOEXEC */
  sd.args[5] = 0xdeadbeefcafebabeULL;

  /* Verify ABS loads of every field (nr, arch, ip lo/hi, args lo/hi) + LEN */
  struct l_sock_filter p_fields[] = {
      INSN(L_BPF_LD | L_BPF_W | L_BPF_ABS, 0, 0, 0), /* nr */
      INSN(L_BPF_JMP | L_BPF_JEQ | L_BPF_K, 0, 14, 257),
      INSN(L_BPF_LD | L_BPF_W | L_BPF_ABS, 0, 0, 4), /* arch */
      INSN(L_BPF_JMP | L_BPF_JEQ | L_BPF_K, 0, 12, L_AUDIT_ARCH_X86_64),
      INSN(L_BPF_LD | L_BPF_W | L_BPF_ABS, 0, 0, 8), /* ip lo */
      INSN(L_BPF_JMP | L_BPF_JEQ | L_BPF_K, 0, 10, 0x3456789au),
      INSN(L_BPF_LD | L_BPF_W | L_BPF_ABS, 0, 0, 12), /* ip hi */
      INSN(L_BPF_JMP | L_BPF_JEQ | L_BPF_K, 0, 8, 0x00007f12u),
      INSN(L_BPF_LD | L_BPF_W | L_BPF_ABS, 0, 0, 56), /* args[5] lo */
      INSN(L_BPF_JMP | L_BPF_JEQ | L_BPF_K, 0, 6, 0xcafebabeu),
      INSN(L_BPF_LD | L_BPF_W | L_BPF_ABS, 0, 0, 60), /* args[5] hi */
      INSN(L_BPF_JMP | L_BPF_JEQ | L_BPF_K, 0, 4, 0xdeadbeefu),
      INSN(L_BPF_LD | L_BPF_W | L_BPF_LEN, 0, 0, 0), /* sizeof(seccomp_data) */
      INSN(L_BPF_JMP | L_BPF_JEQ | L_BPF_K, 0, 2, 64),
      INSN(L_BPF_LD | L_BPF_MEM, 0, 0, 15), /* zero-init scratch M[15] */
      INSN(L_BPF_JMP | L_BPF_JEQ | L_BPF_K, 1, 0, 0),
      INSN(L_BPF_RET | L_BPF_K, 0, 0, L_SECCOMP_RET_ERRNO | EPERM),
      INSN(L_BPF_RET | L_BPF_K, 0, 0, L_SECCOMP_RET_ALLOW),
  };
  CHECK_EQ(lseccomp_verify_bpf(p_fields, 18), 0, "field-check BPF verifies");
  CHECK_EQ(lseccomp_run_bpf(p_fields, 18, &sd), L_SECCOMP_RET_ALLOW,
           "all seccomp_data fields + LEN + zeroed M[15] match");

  /* Verify ALU + ST/STX + TAX/TXA + RET|A:
     ((100 + 20) - 10) * 3 / 11 = 30; 30 % 7 = 2; (2 << 4) = 32; 32 >> 1 = 16;
     (16 | 5) = 21; (21 & 0xF) = 5; (5 ^ 0xF) = 10; return ERRNO | 10! */
  struct l_sock_filter p_alu[] = {
      INSN(L_BPF_LD | L_BPF_IMM, 0, 0, 100),
      INSN(L_BPF_ALU | L_BPF_ADD | L_BPF_K, 0, 0, 20),
      INSN(L_BPF_LDX | L_BPF_IMM, 0, 0, 10),
      INSN(L_BPF_ALU | L_BPF_SUB | L_BPF_X, 0, 0, 0),  /* 110 */
      INSN(L_BPF_ST, 0, 0, 3),                         /* M[3] = 110 */
      INSN(L_BPF_LD | L_BPF_IMM, 0, 0, 3),
      INSN(L_BPF_LDX | L_BPF_MEM, 0, 0, 3),            /* X = 110 */
      INSN(L_BPF_ALU | L_BPF_MUL | L_BPF_X, 0, 0, 0),  /* 330 */
      INSN(L_BPF_ALU | L_BPF_DIV | L_BPF_K, 0, 0, 11), /* 30 */
      INSN(L_BPF_ALU | L_BPF_MOD | L_BPF_K, 0, 0, 7),  /* 2 */
      INSN(L_BPF_MISC | L_BPF_TAX, 0, 0, 0),           /* X = 2 */
      INSN(L_BPF_STX, 0, 0, 4),                        /* M[4] = 2 */
      INSN(L_BPF_LD | L_BPF_MEM, 0, 0, 4),             /* A = 2 */
      INSN(L_BPF_ALU | L_BPF_LSH | L_BPF_K, 0, 0, 4),  /* 32 */
      INSN(L_BPF_ALU | L_BPF_RSH | L_BPF_K, 0, 0, 1),  /* 16 */
      INSN(L_BPF_ALU | L_BPF_OR | L_BPF_K, 0, 0, 5),   /* 21 */
      INSN(L_BPF_ALU | L_BPF_AND | L_BPF_K, 0, 0, 0xF),/* 5 */
      INSN(L_BPF_ALU | L_BPF_XOR | L_BPF_K, 0, 0, 0xF),/* 10 */
      INSN(L_BPF_ALU | L_BPF_OR | L_BPF_K, 0, 0, L_SECCOMP_RET_ERRNO),
      INSN(L_BPF_RET | L_BPF_A, 0, 0, 0),
  };
  CHECK_EQ(lseccomp_verify_bpf(p_alu, 20), 0, "ALU/scratch/RET|A BPF verifies");
  CHECK_EQ(lseccomp_run_bpf(p_alu, 20, &sd), L_SECCOMP_RET_ERRNO | 10u,
           "ALU/scratch/RET|A produces exact ERRNO|10");

  /* Unsigned JGT / JGE / JSET + NEG + JA */
  struct l_sock_filter p_jmp[] = {
      INSN(L_BPF_LD | L_BPF_IMM, 0, 0, 0x80000000u),
      INSN(L_BPF_JMP | L_BPF_JGT | L_BPF_K, 0, 6, 1u), /* unsigned 0x80000000 > 1 */
      INSN(L_BPF_JMP | L_BPF_JGE | L_BPF_K, 0, 5, 0x80000000u),
      INSN(L_BPF_JMP | L_BPF_JSET | L_BPF_K, 0, 4, 0x80000000u),
      INSN(L_BPF_LD | L_BPF_IMM, 0, 0, 5),
      INSN(L_BPF_ALU | L_BPF_NEG, 0, 0, 0), /* -5 = 0xFFFFFFFB */
      INSN(L_BPF_JMP | L_BPF_JEQ | L_BPF_K, 1, 0, 0xFFFFFFFBu),
      INSN(L_BPF_RET | L_BPF_K, 0, 0, L_SECCOMP_RET_ERRNO | EINVAL),
      INSN(L_BPF_JMP | L_BPF_JA, 0, 0, 1),
      INSN(L_BPF_RET | L_BPF_K, 0, 0, L_SECCOMP_RET_ERRNO | EPERM),
      INSN(L_BPF_RET | L_BPF_K, 0, 0, L_SECCOMP_RET_ALLOW),
  };
  CHECK_EQ(lseccomp_verify_bpf(p_jmp, 11), 0, "unsigned JMP + NEG + JA verifies");
  CHECK_EQ(lseccomp_run_bpf(p_jmp, 11, &sd), L_SECCOMP_RET_ALLOW,
           "unsigned JGT/JGE/JSET + NEG + JA execute accurately");

  /* CRITICAL NEGATIVE: runtime DIV|X and MOD|X with X == 0 MUST NOT CRASH! */
  struct l_sock_filter rdiv0[] = {
      INSN(L_BPF_LD | L_BPF_IMM, 0, 0, 42),
      INSN(L_BPF_LDX | L_BPF_IMM, 0, 0, 0),
      INSN(L_BPF_ALU | L_BPF_DIV | L_BPF_X, 0, 0, 0),
      INSN(L_BPF_RET | L_BPF_K, 0, 0, L_SECCOMP_RET_ALLOW),
  };
  struct l_sock_filter rmod0[] = {
      INSN(L_BPF_LD | L_BPF_IMM, 0, 0, 42),
      INSN(L_BPF_LDX | L_BPF_IMM, 0, 0, 0),
      INSN(L_BPF_ALU | L_BPF_MOD | L_BPF_X, 0, 0, 0),
      INSN(L_BPF_RET | L_BPF_K, 0, 0, L_SECCOMP_RET_ALLOW),
  };
  CHECK_EQ(lseccomp_verify_bpf(rdiv0, 4), 0, "runtime DIV|X verifies");
  CHECK_EQ(lseccomp_run_bpf(rdiv0, 4, &sd), L_SECCOMP_RET_KILL_THREAD,
           "NEG: runtime DIV|X with X=0 safely returns KILL_THREAD (no #DE)");
  CHECK_EQ(lseccomp_verify_bpf(rmod0, 4), 0, "runtime MOD|X verifies");
  CHECK_EQ(lseccomp_run_bpf(rmod0, 4, &sd), L_SECCOMP_RET_KILL_THREAD,
           "NEG: runtime MOD|X with X=0 safely returns KILL_THREAD (no #DE)");

  /* Oversized shifts >= 32 return 0 safely without UB */
  struct l_sock_filter sh_big[] = {
      INSN(L_BPF_LD | L_BPF_IMM, 0, 0, 0x12345678u),
      INSN(L_BPF_ALU | L_BPF_LSH | L_BPF_K, 0, 0, 32),
      INSN(L_BPF_JMP | L_BPF_JEQ | L_BPF_K, 0, 3, 0),
      INSN(L_BPF_LD | L_BPF_IMM, 0, 0, 0x12345678u),
      INSN(L_BPF_ALU | L_BPF_RSH | L_BPF_K, 0, 0, 64),
      INSN(L_BPF_JMP | L_BPF_JEQ | L_BPF_K, 1, 0, 0),
      INSN(L_BPF_RET | L_BPF_K, 0, 0, L_SECCOMP_RET_ERRNO | EINVAL),
      INSN(L_BPF_RET | L_BPF_K, 0, 0, L_SECCOMP_RET_ALLOW),
  };
  CHECK_EQ(lseccomp_verify_bpf(sh_big, 8), 0, "large shift BPF verifies");
  CHECK_EQ(lseccomp_run_bpf(sh_big, 8, &sd), L_SECCOMP_RET_ALLOW,
           "shifts >= 32 yield 0 cleanly");
}

static void test_chrome_sized_661_insn_filter(void) {
  /* Build a realistic 661-instruction Chrome-sized seccomp filter:
     - Checks AUDIT_ARCH_X86_64 (else KILL_PROCESS)
     - 325 syscall checks: allows even numbers 0..200, TRAPs openat(257) w/ data=7,
       ERRNO(EPERM)s socket(41), KILL_PROCESSes ptrace(101), pads realistic
       dispatch tree to exactly 661 instructions. */
  static struct l_sock_filter prog[661];
  uint32_t n = 0;

  /* 0..2: check arch */
  prog[n++] = INSN(L_BPF_LD | L_BPF_W | L_BPF_ABS, 0, 0, 4);
  prog[n++] = INSN(L_BPF_JMP | L_BPF_JEQ | L_BPF_K, 1, 0, L_AUDIT_ARCH_X86_64);
  prog[n++] = INSN(L_BPF_RET | L_BPF_K, 0, 0, L_SECCOMP_RET_KILL_PROCESS);
  /* 3: load nr */
  prog[n++] = INSN(L_BPF_LD | L_BPF_W | L_BPF_ABS, 0, 0, 0);

  /* Special rules: openat(257)->TRAP|7, socket(41)->ERRNO|EPERM, ptrace(101)->KILL_PROCESS */
  prog[n++] = INSN(L_BPF_JMP | L_BPF_JEQ | L_BPF_K, 0, 1, 257);
  prog[n++] = INSN(L_BPF_RET | L_BPF_K, 0, 0, L_SECCOMP_RET_TRAP | 7u);
  prog[n++] = INSN(L_BPF_JMP | L_BPF_JEQ | L_BPF_K, 0, 1, 41);
  prog[n++] = INSN(L_BPF_RET | L_BPF_K, 0, 0, L_SECCOMP_RET_ERRNO | EPERM);
  prog[n++] = INSN(L_BPF_JMP | L_BPF_JEQ | L_BPF_K, 0, 1, 101);
  prog[n++] = INSN(L_BPF_RET | L_BPF_K, 0, 0, L_SECCOMP_RET_KILL_PROCESS);

  /* Fill remaining pairs up to 660 insns: allowlist syscalls 0..324 (except 41,101,257) */
  uint32_t nr = 0;
  while (n + 3 <= 661) {
    if (nr == 41 || nr == 101 || nr == 257) nr++;
    prog[n++] = INSN(L_BPF_JMP | L_BPF_JEQ | L_BPF_K, 0, 1, nr);
    prog[n++] = INSN(L_BPF_RET | L_BPF_K, 0, 0, L_SECCOMP_RET_ALLOW);
    nr++;
  }
  while (n < 660) {
    prog[n++] = INSN(L_BPF_LD | L_BPF_W | L_BPF_ABS, 0, 0, 0);
  }
  prog[n++] = INSN(L_BPF_RET | L_BPF_K, 0, 0, L_SECCOMP_RET_ERRNO | ENOSYS);
  CHECK_EQ(n, 661, "constructed exact 661-insn Chrome-scale filter");
  CHECK_EQ(lseccomp_verify_bpf(prog, n), 0, "661-insn Chrome filter verifies");

  struct l_seccomp_data sd;
  memset(&sd, 0, sizeof(sd));
  sd.arch = L_AUDIT_ARCH_X86_64;

  sd.nr = 0; /* read */
  CHECK_EQ(lseccomp_run_bpf(prog, n, &sd), L_SECCOMP_RET_ALLOW,
           "661-insn filter allows read(0)");
  sd.nr = 257; /* openat */
  CHECK_EQ(lseccomp_run_bpf(prog, n, &sd), L_SECCOMP_RET_TRAP | 7u,
           "661-insn filter TRAPs openat(257) with data=7");
  sd.nr = 41; /* socket */
  CHECK_EQ(lseccomp_run_bpf(prog, n, &sd), L_SECCOMP_RET_ERRNO | EPERM,
           "661-insn filter returns EPERM on socket(41)");
  sd.nr = 101; /* ptrace */
  CHECK_EQ(lseccomp_run_bpf(prog, n, &sd), L_SECCOMP_RET_KILL_PROCESS,
           "661-insn filter returns KILL_PROCESS on ptrace(101)");
  sd.nr = 399; /* unlisted */
  CHECK_EQ(lseccomp_run_bpf(prog, n, &sd), L_SECCOMP_RET_ERRNO | ENOSYS,
           "661-insn filter default denies unlisted syscall with ENOSYS");

  /* NEGATIVE: wrong arch MUST trigger KILL_PROCESS */
  sd.arch = L_AUDIT_ARCH_AARCH64;
  sd.nr = 0;
  CHECK_EQ(lseccomp_run_bpf(prog, n, &sd), L_SECCOMP_RET_KILL_PROCESS,
           "NEG: wrong AUDIT_ARCH triggers KILL_PROCESS");
}

static void test_filter_stacking_precedence(void) {
  /* Verify exact severity rank ordering:
     KILL_PROCESS(0) < KILL_THREAD(1) < TRAP(2) < ERRNO(3) < TRACE(4) < LOG(5) < ALLOW(6) */
  CHECK(lseccomp_action_rank(L_SECCOMP_RET_KILL_PROCESS) <
            lseccomp_action_rank(L_SECCOMP_RET_KILL_THREAD),
        "KILL_PROCESS beats KILL_THREAD (despite 0x80000000 > 0x0)");
  CHECK(lseccomp_action_rank(L_SECCOMP_RET_KILL_THREAD) <
            lseccomp_action_rank(L_SECCOMP_RET_TRAP),
        "KILL_THREAD beats TRAP");
  CHECK(lseccomp_action_rank(L_SECCOMP_RET_TRAP) <
            lseccomp_action_rank(L_SECCOMP_RET_ERRNO | EPERM),
        "TRAP beats ERRNO");
  CHECK(lseccomp_action_rank(L_SECCOMP_RET_ERRNO | EPERM) <
            lseccomp_action_rank(L_SECCOMP_RET_TRACE),
        "ERRNO beats TRACE");
  CHECK(lseccomp_action_rank(L_SECCOMP_RET_TRACE) <
            lseccomp_action_rank(L_SECCOMP_RET_LOG),
        "TRACE beats LOG");
  CHECK(lseccomp_action_rank(L_SECCOMP_RET_LOG) <
            lseccomp_action_rank(L_SECCOMP_RET_ALLOW),
        "LOG beats ALLOW");
  CHECK_EQ(lseccomp_action_rank(0x12340000u), 0,
           "NEG: unknown action fails closed as highest severity");

  /* Chain evaluation tests */
  struct l_sock_filter f_allow = INSN(L_BPF_RET | L_BPF_K, 0, 0, L_SECCOMP_RET_ALLOW);
  struct l_sock_filter f_log = INSN(L_BPF_RET | L_BPF_K, 0, 0, L_SECCOMP_RET_LOG);
  struct l_sock_filter f_eperm = INSN(L_BPF_RET | L_BPF_K, 0, 0, L_SECCOMP_RET_ERRNO | EPERM);
  struct l_sock_filter f_eacces = INSN(L_BPF_RET | L_BPF_K, 0, 0, L_SECCOMP_RET_ERRNO | EACCES);
  struct l_sock_filter f_trap = INSN(L_BPF_RET | L_BPF_K, 0, 0, L_SECCOMP_RET_TRAP | 9u);
  struct l_sock_filter f_killt = INSN(L_BPF_RET | L_BPF_K, 0, 0, L_SECCOMP_RET_KILL_THREAD);
  struct l_sock_filter f_killp = INSN(L_BPF_RET | L_BPF_K, 0, 0, L_SECCOMP_RET_KILL_PROCESS);

  struct l_seccomp_data sd;
  memset(&sd, 0, sizeof(sd));
  sd.arch = L_AUDIT_ARCH_X86_64;

  /* Older filter denies with ERRNO|EPERM; newer filter says ALLOW -> EPERM MUST WIN! */
  struct lseccomp_prog_view c1[2] = {{&f_eperm, 1, 0}, {&f_allow, 1, 0}};
  CHECK_EQ(lseccomp_eval_chain(c1, 2, &sd), L_SECCOMP_RET_ERRNO | EPERM,
           "NEG: newer ALLOW cannot weaken older ERRNO|EPERM");

  /* Equal severity tiebreak: older ERRNO|EPERM + newer ERRNO|EACCES -> newest wins! */
  struct lseccomp_prog_view c2[2] = {{&f_eperm, 1, 0}, {&f_eacces, 1, 0}};
  CHECK_EQ(lseccomp_eval_chain(c2, 2, &sd), L_SECCOMP_RET_ERRNO | EACCES,
           "equal-severity tiebreak: newest filter wins (EACCES over EPERM)");

  /* KILL_PROCESS beats KILL_THREAD regardless of install order! */
  struct lseccomp_prog_view c3[3] = {
      {&f_killp, 1, 0}, {&f_killt, 1, 0}, {&f_allow, 1, 0}};
  CHECK_EQ(lseccomp_eval_chain(c3, 3, &sd), L_SECCOMP_RET_KILL_PROCESS,
           "older KILL_PROCESS beats newer KILL_THREAD + ALLOW");

  /* TRAP beats ERRNO + LOG + ALLOW */
  struct lseccomp_prog_view c4[4] = {
      {&f_log, 1, 0}, {&f_eperm, 1, 0}, {&f_trap, 1, 0}, {&f_allow, 1, 0}};
  CHECK_EQ(lseccomp_eval_chain(c4, 4, &sd), L_SECCOMP_RET_TRAP | 9u,
           "TRAP beats ERRNO, LOG, and ALLOW");
}

static void test_strict_mode_and_action_avail(void) {
  /* x86_64 strict mode allows ONLY read(0), write(1), rt_sigreturn(15), _exit(60) */
  CHECK_EQ(lseccomp_strict_allowed(L_AUDIT_ARCH_X86_64, 0), 1, "x64 strict allows read");
  CHECK_EQ(lseccomp_strict_allowed(L_AUDIT_ARCH_X86_64, 1), 1, "x64 strict allows write");
  CHECK_EQ(lseccomp_strict_allowed(L_AUDIT_ARCH_X86_64, 15), 1, "x64 strict allows rt_sigreturn");
  CHECK_EQ(lseccomp_strict_allowed(L_AUDIT_ARCH_X86_64, 60), 1, "x64 strict allows _exit");
  CHECK_EQ(lseccomp_strict_allowed(L_AUDIT_ARCH_X86_64, 2), 0, "NEG: x64 strict blocks open");
  CHECK_EQ(lseccomp_strict_allowed(L_AUDIT_ARCH_X86_64, 41), 0, "NEG: x64 strict blocks socket");
  CHECK_EQ(lseccomp_strict_allowed(L_AUDIT_ARCH_X86_64, 59), 0, "NEG: x64 strict blocks execve");
  CHECK_EQ(lseccomp_strict_allowed(L_AUDIT_ARCH_X86_64, 157), 0, "NEG: x64 strict blocks prctl");
  CHECK_EQ(lseccomp_strict_allowed(L_AUDIT_ARCH_X86_64, 231), 0, "NEG: x64 strict blocks exit_group");

  /* AArch64 strict mode allows ONLY read(63), write(64), exit(93), rt_sigreturn(139) */
  CHECK_EQ(lseccomp_strict_allowed(L_AUDIT_ARCH_AARCH64, 63), 1, "arm64 strict allows read");
  CHECK_EQ(lseccomp_strict_allowed(L_AUDIT_ARCH_AARCH64, 64), 1, "arm64 strict allows write");
  CHECK_EQ(lseccomp_strict_allowed(L_AUDIT_ARCH_AARCH64, 93), 1, "arm64 strict allows exit");
  CHECK_EQ(lseccomp_strict_allowed(L_AUDIT_ARCH_AARCH64, 139), 1, "arm64 strict allows rt_sigreturn");
  CHECK_EQ(lseccomp_strict_allowed(L_AUDIT_ARCH_AARCH64, 56), 0, "NEG: arm64 strict blocks openat");
  CHECK_EQ(lseccomp_strict_allowed(L_AUDIT_ARCH_AARCH64, 198), 0, "NEG: arm64 strict blocks socket");

  /* SECCOMP_GET_ACTION_AVAIL */
  CHECK_EQ(lseccomp_action_avail(L_SECCOMP_RET_KILL_PROCESS), 0, "avail: KILL_PROCESS");
  CHECK_EQ(lseccomp_action_avail(L_SECCOMP_RET_KILL_THREAD), 0, "avail: KILL_THREAD");
  CHECK_EQ(lseccomp_action_avail(L_SECCOMP_RET_TRAP), 0, "avail: TRAP");
  CHECK_EQ(lseccomp_action_avail(L_SECCOMP_RET_ERRNO), 0, "avail: ERRNO");
  CHECK_EQ(lseccomp_action_avail(L_SECCOMP_RET_TRACE), 0, "avail: TRACE");
  CHECK_EQ(lseccomp_action_avail(L_SECCOMP_RET_LOG), 0, "avail: LOG");
  CHECK_EQ(lseccomp_action_avail(L_SECCOMP_RET_ALLOW), 0, "avail: ALLOW");
  CHECK_EQ(lseccomp_action_avail(0x12340000u), -EOPNOTSUPP, "NEG: bogus action -> -EOPNOTSUPP");

  /* BPF_NEG edge cases including 0x80000000u (must use unsigned 0u - A, no UB). */
  struct l_sock_filter neg_prog[] = {
      {L_BPF_LD | L_BPF_W | L_BPF_ABS, 0, 0, 16}, /* args[0] low 32 bits */
      {L_BPF_ALU | L_BPF_NEG, 0, 0, 0},
      {L_BPF_RET | L_BPF_A, 0, 0, 0},
  };
  CHECK_EQ(lseccomp_verify_bpf(neg_prog, 3), 0, "verify: BPF_NEG prog");
  struct l_seccomp_data sd;
  memset(&sd, 0, sizeof(sd));
  sd.args[0] = 0x80000000ULL;
  CHECK_EQ(lseccomp_run_bpf(neg_prog, 3, &sd), 0x80000000u,
           "BPF_NEG(0x80000000) == 0x80000000 (no signed overflow UB)");
  sd.args[0] = 0ULL;
  CHECK_EQ(lseccomp_run_bpf(neg_prog, 3, &sd), 0u, "BPF_NEG(0) == 0");
  sd.args[0] = 1ULL;
  CHECK_EQ(lseccomp_run_bpf(neg_prog, 3, &sd), 0xffffffffu, "BPF_NEG(1) == 0xffffffff");
  sd.args[0] = 0xffffffffULL;
  CHECK_EQ(lseccomp_run_bpf(neg_prog, 3, &sd), 1u, "BPF_NEG(0xffffffff) == 1");
}

static void test_allow_bitmap_cache_soundness(void) {
  /* Filter with:
   * - arch check (X86_64 only)
   * - nr == 0 (read): unconditional ALLOW (no arg/ip read) -> MUST cache = 1
   * - nr == 228 (clock_gettime): unconditional ALLOW -> MUST cache = 1
   * - nr == 202 (futex): inspects args[1] (off 24) and allows if 0 -> MUST NOT cache (0)!
   * - nr == 16 (ioctl): inspects instruction_pointer (off 8) -> MUST NOT cache (0)!
   * - nr == 41 (socket): ERRNO(EPERM) -> MUST NOT cache (0)!
   * - nr == 59 (execve): KILL_PROCESS -> MUST NOT cache (0)!
   * - nr == 257 (openat): RET_LOG -> MUST NOT cache (0)!
   * - default: RET_ALLOW (unconditional) -> other nrs in 0..511 MUST cache = 1
   */
  struct l_sock_filter filt[] = {
      /* 0 */ INSN(L_BPF_LD | L_BPF_W | L_BPF_ABS, 0, 0, 4), /* arch */
      /* 1 */ INSN(L_BPF_JMP | L_BPF_JEQ | L_BPF_K, 1, 0, L_AUDIT_ARCH_X86_64),
      /* 2 */ INSN(L_BPF_RET | L_BPF_K, 0, 0, L_SECCOMP_RET_KILL_PROCESS),
      /* 3 */ INSN(L_BPF_LD | L_BPF_W | L_BPF_ABS, 0, 0, 0), /* nr */
      /* 4 */ INSN(L_BPF_JMP | L_BPF_JEQ | L_BPF_K, 0, 1, 0),
      /* 5 */ INSN(L_BPF_RET | L_BPF_K, 0, 0, L_SECCOMP_RET_ALLOW),
      /* 6 */ INSN(L_BPF_JMP | L_BPF_JEQ | L_BPF_K, 0, 1, 228),
      /* 7 */ INSN(L_BPF_RET | L_BPF_K, 0, 0, L_SECCOMP_RET_ALLOW),
      /* 8 */ INSN(L_BPF_JMP | L_BPF_JEQ | L_BPF_K, 0, 3, 202), /* futex */
      /* 9 */ INSN(L_BPF_LD | L_BPF_W | L_BPF_ABS, 0, 0, 24),   /* args[1] lo */
      /* 10 */ INSN(L_BPF_JMP | L_BPF_JEQ | L_BPF_K, 0, 1, 0),
      /* 11 */ INSN(L_BPF_RET | L_BPF_K, 0, 0, L_SECCOMP_RET_ALLOW),
      /* 12 */ INSN(L_BPF_JMP | L_BPF_JEQ | L_BPF_K, 0, 2, 16), /* ioctl */
      /* 13 */ INSN(L_BPF_LD | L_BPF_W | L_BPF_ABS, 0, 0, 8),   /* ip lo */
      /* 14 */ INSN(L_BPF_RET | L_BPF_K, 0, 0, L_SECCOMP_RET_ALLOW),
      /* 15 */ INSN(L_BPF_JMP | L_BPF_JEQ | L_BPF_K, 0, 1, 41),
      /* 16 */ INSN(L_BPF_RET | L_BPF_K, 0, 0, L_SECCOMP_RET_ERRNO | EPERM),
      /* 17 */ INSN(L_BPF_JMP | L_BPF_JEQ | L_BPF_K, 0, 1, 59),
      /* 18 */ INSN(L_BPF_RET | L_BPF_K, 0, 0, L_SECCOMP_RET_KILL_PROCESS),
      /* 19 */ INSN(L_BPF_JMP | L_BPF_JEQ | L_BPF_K, 0, 1, 257),
      /* 20 */ INSN(L_BPF_RET | L_BPF_K, 0, 0, L_SECCOMP_RET_LOG),
      /* 21 */ INSN(L_BPF_RET | L_BPF_K, 0, 0, L_SECCOMP_RET_ALLOW),
  };
  uint32_t flen = (uint32_t)(sizeof(filt) / sizeof(filt[0]));
  CHECK_EQ(lseccomp_verify_bpf(filt, flen), 0, "bitmap test filter verifies");

  uint64_t bmp[L_SECCOMP_CACHE_WORDS];
  lseccomp_build_allow_bitmap(filt, flen, L_AUDIT_ARCH_X86_64, bmp);

  CHECK_EQ(lseccomp_bitmap_test(bmp, 0), 1, "bitmap: read(0) cached ALLOW");
  CHECK_EQ(lseccomp_bitmap_test(bmp, 228), 1, "bitmap: clock_gettime(228) cached ALLOW");
  CHECK_EQ(lseccomp_bitmap_test(bmp, 1), 1, "bitmap: default ALLOW nr=1 cached");
  CHECK_EQ(lseccomp_bitmap_test(bmp, 511), 1, "bitmap: nr=511 cached ALLOW");
  CHECK_EQ(lseccomp_bitmap_test(bmp, 512), 0, "bitmap: nr>=512 never cached");
  CHECK_EQ(lseccomp_bitmap_test(bmp, 202), 0,
           "NEG bitmap: arg-inspecting futex(202) MUST NOT be cached");
  CHECK_EQ(lseccomp_bitmap_test(bmp, 16), 0,
           "NEG bitmap: IP-inspecting ioctl(16) MUST NOT be cached");
  CHECK_EQ(lseccomp_bitmap_test(bmp, 41), 0,
           "NEG bitmap: ERRNO socket(41) MUST NOT be cached");
  CHECK_EQ(lseccomp_bitmap_test(bmp, 59), 0,
           "NEG bitmap: KILL execve(59) MUST NOT be cached");
  CHECK_EQ(lseccomp_bitmap_test(bmp, 257), 0,
           "NEG bitmap: LOG openat(257) MUST NOT be cached");

  /* Wrong arch produces an all-zero bitmap */
  uint64_t wrong_bmp[L_SECCOMP_CACHE_WORDS];
  lseccomp_build_allow_bitmap(filt, flen, L_AUDIT_ARCH_AARCH64, wrong_bmp);
  for (uint32_t w = 0; w < L_SECCOMP_CACHE_WORDS; w++) {
    CHECK_EQ(wrong_bmp[w], 0ULL, "NEG bitmap: wrong arch -> all zero");
  }

  /* Verify stacked bitmap intersection: filter 2 denies nr=228 */
  struct l_sock_filter filt2[] = {
      INSN(L_BPF_LD | L_BPF_W | L_BPF_ABS, 0, 0, 0),
      INSN(L_BPF_JMP | L_BPF_JEQ | L_BPF_K, 0, 1, 228),
      INSN(L_BPF_RET | L_BPF_K, 0, 0, L_SECCOMP_RET_ERRNO | EACCES),
      INSN(L_BPF_RET | L_BPF_K, 0, 0, L_SECCOMP_RET_ALLOW),
  };
  uint64_t bmp2[L_SECCOMP_CACHE_WORDS];
  lseccomp_build_allow_bitmap(filt2, 4, L_AUDIT_ARCH_X86_64, bmp2);
  for (uint32_t w = 0; w < L_SECCOMP_CACHE_WORDS; w++) bmp2[w] &= bmp[w];
  CHECK_EQ(lseccomp_bitmap_test(bmp2, 0), 1, "stacked bitmap: read(0) still ALLOW");
  CHECK_EQ(lseccomp_bitmap_test(bmp2, 228), 0, "NEG stacked bitmap: clock_gettime(228) cleared");
  CHECK_EQ(lseccomp_bitmap_test(bmp2, 202), 0, "NEG stacked bitmap: futex(202) stays cleared");
}

int main(void) {
  test_uapi_abi_parity();
  test_verifier_negative_rejections();
  test_interpreter_full_isa_and_div0_safety();
  test_chrome_sized_661_insn_filter();
  test_filter_stacking_precedence();
  test_strict_mode_and_action_avail();
  test_allow_bitmap_cache_soundness();

  printf("seccomp_bpf_test_host: %d passed, %d failed\n", g_pass, g_fail);
  return g_fail == 0 ? 0 : 1;
}
