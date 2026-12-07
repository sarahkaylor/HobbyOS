#!/usr/bin/env python3
"""Real x86_64 (and ARM64) QEMU integration test for page-cache slot reclaim
past PCACHE_MAX_ENTRIES (4096) during real user-space syscalls + post-reclaim
#! script exec via native SYS_EXEC.

Proves both Bug A (x64 general_interrupt_handler / kernel_thread_exit_jump
leaving lock_audit_in_irq() stuck at 1 across syscalls and idle CPUs, silently
disabling pc_reclaim_one_slot()) and Bug B (linux_execve_try_compat() falling
back to LX_EXEC_NATIVE on -ENOMEM and executing #!/bin/bash as machine code):

  1. Builds an ext2 rootfs with >4200 unique regular files (default 4300 > 4096)
     plus a real static Linux-ABI /bin/bash and a 0755 #!/bin/bash script.
  2. Boots HobbyOS in 4-core SMP QEMU with QMP attached.
  3. Phase 1: Real Linux-ABI ELF opens, mmaps (PROT_READ|MAP_PRIVATE), faults &
     verifies unique bytes, munmaps, and closes all 4300 unique files via real
     user-space syscalls (forcing pc_objects[4096] overflow + slot eviction).
  4. Phase 2: Real native XSESSION.BIN fork()+execve()s a 0755 #!/bin/bash
     script via native SYS_EXEC -> linux_execve_try_compat() -> /bin/bash.
  5. Phase 3: While guest sleeps (all 4 CPUs idle), inspects live kernel state
     via QMP `xp` using symbols from hobbyos.elf:
       - ls_pc[0..3].in_irq == 0 (no CPU stuck with in_irq=1 while idle)
       - st_evictions > 0 and pc_slot_reclaim_hand > 0
       - st_objects <= 4096
"""

from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import time

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MK_CHROME_DISK = os.path.join(REPO, "tools", "chrome", "mk_chrome_disk.py")

# struct ls_cpu_state in src/kernel/lockscale.c: 256 bytes, in_irq at offset 255
LS_CPU_STATE_STRIDE = 256
LS_CPU_STATE_IN_IRQ_OFF = 255


def find_tool(names: list[str]) -> str | None:
    search = os.pathsep.join(
        [
            os.environ.get("PATH", ""),
            "/opt/homebrew/opt/llvm/bin",
            "/opt/homebrew/opt/e2fsprogs/sbin",
            "/opt/homebrew/opt/e2fsprogs/bin",
            "/opt/homebrew/sbin",
            "/opt/homebrew/bin",
            "/usr/local/sbin",
            "/usr/local/bin",
            "/usr/sbin",
            "/sbin",
            "/usr/bin",
            "/bin",
        ]
    )
    for n in names:
        hit = shutil.which(n, path=search)
        if hit:
            return hit
    return None


class QmpClient:
    def __init__(self, sock_path: str, timeout_s: float = 15.0) -> None:
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.settimeout(5.0)
        deadline = time.time() + timeout_s
        while True:
            try:
                self.sock.connect(sock_path)
                break
            except OSError:
                if time.time() >= deadline:
                    raise
                time.sleep(0.1)
        self.buf = b""
        self._recv_msg()  # greeting
        self.cmd("qmp_capabilities")

    def _recv_msg(self) -> dict:
        while True:
            nl = self.buf.find(b"\n")
            if nl >= 0:
                line = self.buf[:nl]
                self.buf = self.buf[nl + 1 :]
                if line.strip():
                    return json.loads(line.decode("utf-8", errors="replace"))
            chunk = self.sock.recv(4096)
            if not chunk:
                raise EOFError("QMP socket closed")
            self.buf += chunk

    def cmd(self, execute: str, arguments: dict | None = None) -> dict:
        req: dict = {"execute": execute}
        if arguments:
            req["arguments"] = arguments
        self.sock.sendall((json.dumps(req) + "\n").encode("utf-8"))
        while True:
            msg = self._recv_msg()
            if "return" in msg or "error" in msg:
                return msg

    def hmp(self, command_line: str) -> str:
        res = self.cmd("human-monitor-command", {"command-line": command_line})
        if "error" in res:
            raise RuntimeError(f"QMP HMP error for {command_line!r}: {res['error']}")
        return str(res.get("return", ""))

    def read_u64(self, paddr: int) -> int:
        out = self.hmp(f"xp /1gx 0x{paddr:x}")
        m = re.search(r":\s*0x([0-9a-fA-F]+)", out)
        if not m:
            raise RuntimeError(f"cannot parse xp /1gx output: {out!r}")
        return int(m.group(1), 16)

    def read_u32(self, paddr: int) -> int:
        out = self.hmp(f"xp /1wx 0x{paddr:x}")
        m = re.search(r":\s*0x([0-9a-fA-F]+)", out)
        if not m:
            raise RuntimeError(f"cannot parse xp /1wx output: {out!r}")
        return int(m.group(1), 16)

    def read_u8(self, paddr: int) -> int:
        out = self.hmp(f"xp /1bx 0x{paddr:x}")
        m = re.search(r":\s*0x([0-9a-fA-F]+)", out)
        if not m:
            raise RuntimeError(f"cannot parse xp /1bx output: {out!r}")
        return int(m.group(1), 16)

    def close(self) -> None:
        try:
            self.sock.close()
        except OSError:
            pass


def resolve_kernel_syms(elf_path: str, names: list[str]) -> dict[str, tuple[int, int]]:
    nm = find_tool(["llvm-nm", "nm"])
    if not nm:
        raise RuntimeError("missing llvm-nm/nm")
    out = subprocess.check_output([nm, "-S", elf_path], text=True)
    want = set(names)
    found: dict[str, tuple[int, int]] = {}
    for line in out.splitlines():
        parts = line.split()
        if len(parts) == 4:
            addr_s, size_s, _typ, sym = parts
            if sym in want:
                found[sym] = (int(addr_s, 16), int(size_s, 16))
        elif len(parts) == 3:
            addr_s, _typ, sym = parts
            if sym in want:
                found[sym] = (int(addr_s, 16), 0)
    missing = [n for n in names if n not in found]
    if missing:
        raise RuntimeError(f"missing kernel symbols in {elf_path}: {missing}")
    return found


LINUX_ELF_COMMON_H = r"""
#include <stdint.h>
#include <stddef.h>

#if defined(__x86_64__)
#define SYS_write      1
#define SYS_close      3
#define SYS_mmap       9
#define SYS_munmap     11
#define SYS_exit_group 231
#define SYS_openat     257

static inline long lsys1(long n, long a0) {
  long r;
  __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a0) : "rcx", "r11", "memory");
  return r;
}
static __attribute__((unused)) inline long lsys2(long n, long a0, long a1) {
  long r;
  __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a0), "S"(a1) : "rcx", "r11", "memory");
  return r;
}
static inline long lsys3(long n, long a0, long a1, long a2) {
  long r;
  __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a0), "S"(a1), "d"(a2) : "rcx", "r11", "memory");
  return r;
}
static __attribute__((unused)) inline long lsys4(long n, long a0, long a1, long a2, long a3) {
  long r;
  register long r10 __asm__("r10") = a3;
  __asm__ volatile("syscall"
                   : "=a"(r)
                   : "a"(n), "D"(a0), "S"(a1), "d"(a2), "r"(r10)
                   : "rcx", "r11", "memory");
  return r;
}
static __attribute__((unused)) inline long lsys6(long n, long a0, long a1, long a2, long a3, long a4, long a5) {
  long r;
  register long r10 __asm__("r10") = a3;
  register long r8 __asm__("r8") = a4;
  register long r9 __asm__("r9") = a5;
  __asm__ volatile("syscall"
                   : "=a"(r)
                   : "a"(n), "D"(a0), "S"(a1), "d"(a2), "r"(r10), "r"(r8), "r"(r9)
                   : "rcx", "r11", "memory");
  return r;
}
#elif defined(__aarch64__)
#define SYS_openat     56
#define SYS_close      57
#define SYS_write      64
#define SYS_exit_group 94
#define SYS_munmap     215
#define SYS_mmap       222

static inline long lsys1(long n, long a0) {
  register long x8 __asm__("x8") = n;
  register long x0 __asm__("x0") = a0;
  __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8) : "memory");
  return x0;
}
static __attribute__((unused)) inline long lsys2(long n, long a0, long a1) {
  register long x8 __asm__("x8") = n;
  register long x0 __asm__("x0") = a0;
  register long x1 __asm__("x1") = a1;
  __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1) : "memory");
  return x0;
}
static inline long lsys3(long n, long a0, long a1, long a2) {
  register long x8 __asm__("x8") = n;
  register long x0 __asm__("x0") = a0;
  register long x1 __asm__("x1") = a1;
  register long x2 __asm__("x2") = a2;
  __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2) : "memory");
  return x0;
}
static __attribute__((unused)) inline long lsys4(long n, long a0, long a1, long a2, long a3) {
  register long x8 __asm__("x8") = n;
  register long x0 __asm__("x0") = a0;
  register long x1 __asm__("x1") = a1;
  register long x2 __asm__("x2") = a2;
  register long x3 __asm__("x3") = a3;
  __asm__ volatile("svc #0"
                   : "+r"(x0)
                   : "r"(x8), "r"(x1), "r"(x2), "r"(x3)
                   : "memory");
  return x0;
}
static __attribute__((unused)) inline long lsys6(long n, long a0, long a1, long a2, long a3, long a4, long a5) {
  register long x8 __asm__("x8") = n;
  register long x0 __asm__("x0") = a0;
  register long x1 __asm__("x1") = a1;
  register long x2 __asm__("x2") = a2;
  register long x3 __asm__("x3") = a3;
  register long x4 __asm__("x4") = a4;
  register long x5 __asm__("x5") = a5;
  __asm__ volatile("svc #0"
                   : "+r"(x0)
                   : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5)
                   : "memory");
  return x0;
}
#endif

static size_t slen(const char *s) {
  size_t n = 0;
  while (s && s[n]) n++;
  return n;
}
static void outs(const char *s) {
  (void)lsys3(SYS_write, 1, (long)s, (long)slen(s));
}
static void outdec(long v) {
  char b[24];
  int i = 23, neg = 0;
  if (v < 0) { neg = 1; v = -v; }
  b[i--] = '\0';
  if (v == 0) b[i--] = '0';
  while (v > 0 && i > 0) { b[i--] = (char)('0' + v % 10); v /= 10; }
  if (neg && i >= 0) b[i--] = '-';
  outs(&b[i + 1]);
}
static void die(int code) {
  (void)lsys1(SYS_exit_group, code);
  for (;;) {}
}

int lmain(int argc, char **argv, char **envp);

__attribute__((used))
void c_start(uint64_t *sp) {
  int argc = (int)sp[0];
  char **argv = (char **)(sp + 1);
  char **envp = argv + argc + 1;
  die(lmain(argc, argv, envp));
}

#if defined(__x86_64__)
__asm__(
".global _start\n"
"_start:\n"
"  mov %rsp, %rdi\n"
"  and $-16, %rsp\n"
"  call c_start\n"
);
#elif defined(__aarch64__)
__asm__(
".global _start\n"
"_start:\n"
"  mov x0, sp\n"
"  bl c_start\n"
);
#endif
"""

LINUX_BASH_C = LINUX_ELF_COMMON_H + r"""
int lmain(int argc, char **argv, char **envp) {
  (void)envp;
  outs("[PCACHE-RECLAIM-TEST] SHEBANG OK argc=");
  outdec(argc);
  if (argc > 1 && argv[1]) {
    outs(" script=");
    outs(argv[1]);
  }
  outs("\n");
  return 0;
}
"""


def make_stress_c(num_files: int) -> str:
    return (
        LINUX_ELF_COMMON_H
        + f"""
#define AT_FDCWD (-100L)
#define O_RDONLY 0L
#define PROT_READ 1L
#define MAP_PRIVATE 2L
#define NUM_FILES {num_files}

static void fmt_path(char *dst, int idx) {{
  int d = idx / 68;
  dst[0] = '/'; dst[1] = 'p'; dst[2] = 'f'; dst[3] = '/';
  dst[4] = 'd';
  dst[5] = (char)('0' + (d / 10) % 10);
  dst[6] = (char)('0' + d % 10);
  dst[7] = '/';
  dst[8] = 'f';
  dst[9]  = (char)('0' + (idx / 1000) % 10);
  dst[10] = (char)('0' + (idx / 100) % 10);
  dst[11] = (char)('0' + (idx / 10) % 10);
  dst[12] = (char)('0' + idx % 10);
  dst[13] = '\\0';
}}

int lmain(int argc, char **argv, char **envp) {{
  (void)argc; (void)argv; (void)envp;
  outs("[PCACHE-RECLAIM-TEST] STRESS_START files=");
  outdec(NUM_FILES);
  outs("\\n");

  int ok = 0;
  int fail = 0;
  long first_err = 0;
  int first_idx = -1;
  char path[32];

  for (int i = 0; i < NUM_FILES; i++) {{
    fmt_path(path, i);
    long fd = lsys4(SYS_openat, AT_FDCWD, (long)path, O_RDONLY, 0);
    if (fd < 0) {{
      if (first_idx < 0) {{ first_idx = i; first_err = fd; }}
      fail++;
      break;
    }}
    long p = lsys6(SYS_mmap, 0, 4096, PROT_READ, MAP_PRIVATE, fd, 0);
    if (p < 0 && p >= -4095) {{
      if (first_idx < 0) {{ first_idx = i; first_err = p; }}
      fail++;
      (void)lsys1(SYS_close, fd);
      break;
    }}
    const volatile char *vp = (const volatile char *)(uintptr_t)p;
    char d0 = (char)('0' + (i / 1000) % 10);
    char d1 = (char)('0' + (i / 100) % 10);
    char d2 = (char)('0' + (i / 10) % 10);
    char d3 = (char)('0' + i % 10);
    int match = (vp[0] == 'f' && vp[1] == '=' &&
                 vp[2] == d0 && vp[3] == d1 && vp[4] == d2 && vp[5] == d3);
    (void)lsys2(SYS_munmap, p, 4096);
    (void)lsys1(SYS_close, fd);
    if (!match) {{
      if (first_idx < 0) {{ first_idx = i; first_err = -999; }}
      fail++;
      break;
    }}
    ok++;
    if (((i + 1) % 1000) == 0 || i + 1 == NUM_FILES) {{
      outs("[PCACHE-RECLAIM-TEST] progress=");
      outdec(i + 1);
      outs("/");
      outdec(NUM_FILES);
      outs("\\n");
    }}
  }}

  outs("[PCACHE-RECLAIM-TEST] STRESS_DONE ok=");
  outdec(ok);
  outs(" fail=");
  outdec(fail);
  outs(" first_err=");
  outdec(first_err);
  outs(" first_idx=");
  outdec(first_idx);
  outs("\\n");
  return (fail == 0 && ok == NUM_FILES) ? 0 : 1;
}}
"""
    )


NATIVE_XSESSION_C = r"""
#include <errno.h>
#include <stdint.h>
#include <sys/wait.h>
#include <unistd.h>
#include "libc.h"
#include "syscall.h"

static void con_dec(long v) {
  char b[24];
  int i = 23, neg = 0;
  if (v < 0) { neg = 1; v = -v; }
  b[i--] = '\0';
  if (v == 0) b[i--] = '0';
  while (v > 0 && i > 0) { b[i--] = (char)('0' + v % 10); v /= 10; }
  if (neg && i >= 0) b[i--] = '-';
  print_console(&b[i + 1]);
}

static int run_fork_exec(const char *path, char *const argv[], char *const envp[]) {
  int pid = fork();
  if (pid < 0) return -100;
  if (pid == 0) {
    execve(path, argv, envp);
    int e = errno;
    print_console("[PCACHE-RECLAIM-TEST] child execve failed errno=");
    con_dec(e);
    print_console(" path=");
    print_console(path);
    print_console("\n");
    _exit(200 + (e & 0x3f));
  }
  int st = 0;
  if (waitpid(pid, &st, 0) != pid) return -101;
  if (WIFEXITED(st)) return WEXITSTATUS(st);
  return -(1000 + WTERMSIG(st));
}

int main(void) {
  print_console("[PCACHE-RECLAIM-TEST] XSESSION start\n");
  char *env[] = { "PATH=/usr/local/bin:/usr/bin:/bin", NULL };

  /* Phase 1: open + mmap + fault + verify >4096 unique ext2 files via real syscalls. */
  char *av_stress[] = { "/usr/local/bin/pcache-stress", NULL };
  int stress_rc = run_fork_exec("/usr/local/bin/pcache-stress", av_stress, env);
  print_console("[PCACHE-RECLAIM-TEST] STRESS_WAIT rc=");
  con_dec(stress_rc);
  print_console("\n");

  /* Phase 2: exec a 0755 #! script via native SYS_EXEC -> linux_execve_try_compat(). */
  char *av_sh[] = { "/usr/local/bin/post-reclaim-script", NULL };
  int sh_rc = run_fork_exec("/usr/local/bin/post-reclaim-script", av_sh, env);
  print_console("[PCACHE-RECLAIM-TEST] SHEBANG_WAIT rc=");
  con_dec(sh_rc);
  print_console("\n");

  /* Phase 3: park in idle so QMP can inspect ls_pc[0..3].in_irq & pcache stats. */
  print_console("[PCACHE-RECLAIM-TEST] IDLE_INSPECT\n");
  (void)usleep(2500000);

  int final_rc = (stress_rc == 0 && sh_rc == 0) ? 0 : 1;
  print_console("[PCACHE-RECLAIM-TEST] DONE rc=");
  con_dec(final_rc);
  print_console("\n");
  (void)syscall(SYS_POWEROFF, 0);
  return final_rc;
}
"""


def compile_native_bin(arch: str, src_c: str, out_bin: str, td: str, name: str) -> None:
    cc = find_tool(["clang"])
    ld = find_tool(["ld.lld"])
    objcopy = find_tool(["llvm-objcopy"])
    if not (cc and ld and objcopy):
        raise RuntimeError(f"missing clang/ld.lld/llvm-objcopy: {cc} {ld} {objcopy}")
    res_inc = subprocess.check_output([cc, "-print-resource-dir"], text=True).strip() + "/include"
    c_path = os.path.join(td, f"{name}.c")
    o_path = os.path.join(td, f"{name}.o")
    elf_path = os.path.join(td, f"{name}.elf")
    open(c_path, "w", encoding="utf-8").write(src_c)

    if arch == "intel":
        cflags = [
            "-O2", "-Wall", "-Wextra",
            "-I", os.path.join(REPO, "src/user_include"),
            "-I", os.path.join(REPO, "src/user_include/graphics"),
            "-I", os.path.join(REPO, "src/include"),
            "-I", os.path.join(REPO, "src/libc/include"),
            "--target=x86_64-none-elf", "-ffreestanding", "-mno-red-zone",
            "-nostdinc", "-isystem", res_inc, "-mcmodel=large",
        ]
    else:
        cflags = [
            "-O2", "-Wall", "-Wextra",
            "-I", os.path.join(REPO, "src/user_include"),
            "-I", os.path.join(REPO, "src/user_include/graphics"),
            "-I", os.path.join(REPO, "src/include"),
            "-I", os.path.join(REPO, "src/libc/include"),
            "--target=aarch64-none-elf", "-ffreestanding", "-mcpu=cortex-a53",
            "-mgeneral-regs-only", "-nostdinc", "-isystem", res_inc,
        ]
    subprocess.run([cc, *cflags, "-c", c_path, "-o", o_path], check=True)
    libc_a = os.path.join(REPO, "obj", arch, "libc.a")
    linker_ld = os.path.join(REPO, "src/user/linker.ld")
    subprocess.run([ld, "-T", linker_ld, "-e", "_start", "-o", elf_path, o_path, libc_a], check=True)
    subprocess.run([objcopy, "-O", "binary", elf_path, out_bin], check=True)


def compile_linux_elf(arch: str, src_c: str, out_elf: str, td: str, name: str) -> None:
    cc = find_tool(["clang"])
    ld = find_tool(["ld.lld"])
    if not (cc and ld):
        raise RuntimeError("missing clang or ld.lld")
    res_inc = subprocess.check_output([cc, "-print-resource-dir"], text=True).strip() + "/include"
    c_path = os.path.join(td, f"{name}.c")
    o_path = os.path.join(td, f"{name}.o")
    open(c_path, "w", encoding="utf-8").write(src_c)
    target = "x86_64-unknown-linux-gnu" if arch == "intel" else "aarch64-unknown-linux-gnu"
    cflags = [
        "-Os", "-Wall", "-Wextra", f"--target={target}",
        "-ffreestanding", "-fno-stack-protector", "-fno-pic", "-fno-pie",
        "-nostdinc", "-isystem", res_inc,
    ]
    if arch == "intel":
        cflags += ["-mno-red-zone", "-mno-sse", "-mno-sse2"]
    else:
        cflags += ["-mgeneral-regs-only"]
    subprocess.run([cc, *cflags, "-c", c_path, "-o", o_path], check=True)
    subprocess.run([ld, "-static", "-nostdlib", "-e", "_start", "-o", out_elf, o_path], check=True)
    os.chmod(out_elf, 0o755)


def build_kernel_and_libc(arch: str) -> str:
    stamp = os.path.join(REPO, ".arch-stamp")
    prev = open(stamp, "r", encoding="utf-8").read().strip() if os.path.exists(stamp) else ""
    if prev != arch:
        elf = os.path.join(REPO, "hobbyos.elf")
        if os.path.exists(elf):
            os.unlink(elf)
    cmd = [
        "make", f"ARCH={arch}", "MODE=desktop", "DESKTOP=icewm",
        "LIBC_BUILTIN_OBJS=", "LIBC_X11EXT_BUILTIN_OBJS=",
        "-j8", "hobbyos.elf", f"obj/{arch}/libc.a", f"obj/{arch}/LDHOBBY.SO",
    ]
    subprocess.run(cmd, cwd=REPO, check=True)
    return os.path.join(REPO, "hobbyos.elf")


def run_test(arch: str, num_files: int, timeout_s: int, skip_build: bool, keep_log: str | None) -> int:
    mke2fs = find_tool(["mke2fs", "mkfs.ext2"])
    if not mke2fs:
        print("[ERROR] mke2fs not found", file=sys.stderr)
        return 2
    if num_files <= 4096:
        print(f"[ERROR] --files must be > 4096 (got {num_files})", file=sys.stderr)
        return 2

    if skip_build:
        kernel_elf = os.path.join(REPO, "hobbyos.elf")
    else:
        print(f"[TEST] Building kernel + libc for ARCH={arch} ...", flush=True)
        kernel_elf = build_kernel_and_libc(arch)

    want_syms = ["ls_pc", "st_evictions", "st_objects", "pc_slot_reclaim_hand"]
    if arch == "arm":
        want_syms.extend(["safe_wfi", "start_scheduler"])
    syms = resolve_kernel_syms(kernel_elf, want_syms)
    ls_pc_addr = syms["ls_pc"][0]
    evict_addr = syms["st_evictions"][0]
    objs_addr = syms["st_objects"][0]
    hand_addr = syms["pc_slot_reclaim_hand"][0]
    safe_wfi_addr = syms["safe_wfi"][0] if arch == "arm" else 0
    start_sched_addr = syms["start_scheduler"][0] if arch == "arm" else 0
    print(
        f"[TEST] Symbols: ls_pc=0x{ls_pc_addr:x} st_evictions=0x{evict_addr:x} "
        f"st_objects=0x{objs_addr:x} pc_slot_reclaim_hand=0x{hand_addr:x}",
        flush=True,
    )

    with tempfile.TemporaryDirectory(prefix=f"hb_pcache_{arch}_") as td:
        deb_dir = os.path.join(td, "deb_root")
        for sub in ("usr/bin", "usr/local/bin", "tmp", "boot", "EXT", "pf"):
            os.makedirs(os.path.join(deb_dir, sub), exist_ok=True)
        os.symlink("usr/bin", os.path.join(deb_dir, "bin"))
        os.chmod(os.path.join(deb_dir, "tmp"), 0o1777)

        # Populate >4096 tiny unique files across 64 subdirs so directory scans stay fast.
        num_dirs = (num_files + 67) // 68
        for d in range(num_dirs):
            os.makedirs(os.path.join(deb_dir, "pf", f"d{d:02d}"), exist_ok=True)
        for i in range(num_files):
            d = i // 68
            fp = os.path.join(deb_dir, "pf", f"d{d:02d}", f"f{i:04d}")
            with open(fp, "wb") as f:
                f.write(f"f={i:04d} pcache_reclaim_test_payload\n".encode("ascii"))

        bash_elf = os.path.join(deb_dir, "usr", "bin", "bash")
        stress_elf = os.path.join(deb_dir, "usr", "local", "bin", "pcache-stress")
        compile_linux_elf(arch, LINUX_BASH_C, bash_elf, td, "linux_bash")
        compile_linux_elf(arch, make_stress_c(num_files), stress_elf, td, "pcache_stress")

        post_script = os.path.join(deb_dir, "usr", "local", "bin", "post-reclaim-script")
        open(post_script, "w", encoding="utf-8").write("#!/bin/bash\nexit 0\n")
        os.chmod(post_script, 0o755)

        deb_ext2 = os.path.join(td, "pcache_rootfs.ext2")
        # 4300 files * 4KiB block = ~17.2 MiB + inode tables/metadata -> 48 MiB is ample.
        with open(deb_ext2, "wb") as f:
            f.truncate(48 * 1024 * 1024)
        subprocess.run(
            [
                mke2fs, "-t", "ext2", "-b", "4096", "-I", "256",
                "-N", str(max(8192, num_files + 2048)),
                "-O", "filetype,sparse_super,large_file,^dir_index,^resize_inode,^ext_attr",
                "-m", "0", "-F", "-q", "-d", deb_dir, deb_ext2,
            ],
            check=True,
        )

        hb_root = os.path.join(td, "rootfs_stage")
        os.makedirs(hb_root, exist_ok=True)
        compile_native_bin(
            arch, NATIVE_XSESSION_C, os.path.join(hb_root, "XSESSION.BIN"), td, "xsession"
        )
        shutil.copyfile(
            os.path.join(REPO, "obj", arch, "LDHOBBY.SO"),
            os.path.join(hb_root, "LDHOBBY.SO"),
        )

        esp_dir = os.path.join(td, "esp")
        os.makedirs(os.path.join(esp_dir, "EFI", "BOOT"), exist_ok=True)
        os.makedirs(os.path.join(esp_dir, "boot"), exist_ok=True)
        shutil.copyfile(
            os.path.join(REPO, "bootloader", "BOOTX64.EFI"),
            os.path.join(esp_dir, "EFI", "BOOT", "BOOTX64.EFI"),
        )
        shutil.copyfile(
            os.path.join(REPO, "bootloader", "BOOTAA64.EFI"),
            os.path.join(esp_dir, "EFI", "BOOT", "BOOTAA64.EFI"),
        )
        if arch == "arm":
            objcopy = find_tool(["llvm-objcopy"])
            if not objcopy:
                raise RuntimeError("llvm-objcopy not found for ARM64 hobbyos.bin")
            subprocess.run(
                [objcopy, "-O", "binary", kernel_elf, os.path.join(esp_dir, "boot", "hobbyos.bin")],
                check=True,
            )
            shutil.copyfile(
                os.path.join(REPO, "bootloader", "limine-arm.conf"),
                os.path.join(esp_dir, "boot", "limine.conf"),
            )
        else:
            shutil.copyfile(kernel_elf, os.path.join(esp_dir, "boot", "hobbyos.elf"))
            open(os.path.join(esp_dir, "boot", "limine.conf"), "w", encoding="utf-8").write(
                "timeout: 0\ndefault_entry: 1\n\n/HobbyOS (Intel x86_64)\nprotocol: multiboot1\npath: boot():/boot/hobbyos.elf\n"
            )

        disk_img = os.path.join(td, "disk.img")
        subprocess.run(
            [
                sys.executable, MK_CHROME_DISK,
                "--out", disk_img,
                "--debian-ext2", deb_ext2,
                "--esp-dir", esp_dir,
                "--hobbyos-root-dir", hb_root,
            ],
            check=True,
        )

        serial_path = os.path.join(td, "serial.log")
        qmp_path = os.path.join(td, "qmp.sock")
        if arch == "intel":
            fw_cands = [
                "/opt/homebrew/share/qemu/edk2-x86_64-code.fd",
                os.path.expanduser("~/.local/share/OVMF/OVMF_CODE_4M.fd"),
                "/usr/share/OVMF/OVMF_CODE_4M.fd",
                "/usr/share/OVMF/OVMF_CODE.fd",
            ]
            fw_src = next((p for p in fw_cands if os.path.exists(p)), None)
            if not fw_src:
                raise RuntimeError("OVMF x86_64 firmware not found")
            fw = os.path.join(td, "ovmf.fd")
            shutil.copyfile(fw_src, fw)
            qcmd = [
                find_tool(["qemu-system-x86_64"]) or "qemu-system-x86_64",
                "-M", "q35", "-smp", "4", "-m", "8192M",
                "-drive", f"if=pflash,format=raw,readonly=on,file={fw}",
                "-display", "none", "-serial", f"file:{serial_path}",
                "-qmp", f"unix:{qmp_path},server=on,wait=off",
                "-device", "pcie-root-port,id=pcie.1,bus=pcie.0,slot=1",
                "-drive", f"file={disk_img},format=raw,id=disk0,if=none",
                "-device", "nvme,drive=disk0,serial=1234,bus=pcie.1",
                "-device", "edu", "-netdev", "user,id=net0",
                "-device", "virtio-net-pci,netdev=net0,mac=52:54:00:12:34:56",
                "-device", "virtio-gpu-pci", "-vga", "none",
                "-action", "shutdown=poweroff",
            ]
            if os.path.exists("/dev/kvm") and not os.environ.get("SKIP_KVM"):
                qcmd.append("-enable-kvm")
        else:
            fw_cands = [
                "/opt/homebrew/share/qemu/edk2-aarch64-code.fd",
                os.path.expanduser("~/.local/share/AAVMF/AAVMF_CODE.fd"),
                "/usr/share/AAVMF/AAVMF_CODE.fd",
                "/usr/share/qemu-efi-aarch64/QEMU_EFI.fd",
            ]
            fw = next((p for p in fw_cands if os.path.exists(p)), None)
            if not fw:
                raise RuntimeError("AAVMF aarch64 firmware not found")
            qcmd = [
                find_tool(["qemu-system-aarch64"]) or "qemu-system-aarch64",
                "-M", "virt", "-cpu", "cortex-a53", "-smp", "4", "-m", "8192M",
                "-accel", "tcg,thread=multi", "-bios", fw,
                "-display", "none", "-serial", f"file:{serial_path}",
                "-qmp", f"unix:{qmp_path},server=on,wait=off",
                "-drive", f"if=none,file={disk_img},format=raw,id=hd0",
                "-device", "virtio-blk-device,drive=hd0",
                "-device", "virtio-gpu-device",
                "-netdev", "user,id=net0",
                "-device", "virtio-net-device,netdev=net0,mac=52:54:00:12:34:56",
                "-semihosting", "-action", "shutdown=poweroff",
            ]

        print(f"[TEST] Booting QEMU ({arch}, files={num_files}, timeout={timeout_s}s) ...", flush=True)
        t0 = time.time()
        proc = subprocess.Popen(qcmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        qmp: QmpClient | None = None
        inspected = False
        done_seen = False
        qmp_in_irq: list[int] | None = None
        qmp_evictions = 0
        qmp_objects = 0
        qmp_hand = 0

        try:
            qmp = QmpClient(qmp_path, timeout_s=15.0)
            deadline = t0 + timeout_s
            while time.time() < deadline:
                if os.path.exists(serial_path):
                    txt = open(serial_path, "rb").read().decode("utf-8", errors="replace")
                    if not inspected and "[PCACHE-RECLAIM-TEST] IDLE_INSPECT" in txt:
                        # Give all 4 CPUs a beat to enter idle after printing IDLE_INSPECT.
                        time.sleep(0.25)
                        for attempt in range(4):
                            qmp.cmd("stop")
                            slide = 0
                            if arch == "arm":
                                # Limine ARM64 linux protocol loads hobbyos.bin at a 2 MiB-aligned
                                # base + 0x80000 (slide is a multiple of 0x200000); compute the
                                # exact slide from idle CPU0's live PC vs safe_wfi/start_scheduler.
                                regs_out = qmp.hmp("info registers")
                                mpc = re.search(r"\bPC=([0-9a-fA-F]+)", regs_out)
                                if mpc:
                                    live_pc = int(mpc.group(1), 16)
                                    # Round delta to nearest 0x200000 (2 MiB Limine alignment).
                                    ref = safe_wfi_addr
                                    if abs(((live_pc - safe_wfi_addr) & 0x1FFFFF)) > 0x4000:
                                        ref = start_sched_addr
                                    slide = ((live_pc - ref) + 0x100000) & ~0x1FFFFF
                            in_irq_vec = [
                                qmp.read_u8(
                                    ls_pc_addr + slide + c * LS_CPU_STATE_STRIDE + LS_CPU_STATE_IN_IRQ_OFF
                                )
                                for c in range(4)
                            ]
                            qmp_evictions = qmp.read_u64(evict_addr + slide)
                            qmp_objects = qmp.read_u64(objs_addr + slide)
                            qmp_hand = qmp.read_u32(hand_addr + slide)
                            qmp.cmd("cont")
                            qmp_in_irq = in_irq_vec
                            if all(v == 0 for v in in_irq_vec):
                                break
                            time.sleep(0.08)
                        inspected = True
                    if "[PCACHE-RECLAIM-TEST] DONE rc=" in txt:
                        done_seen = True
                        time.sleep(0.4)
                        break
                if proc.poll() is not None:
                    break
                time.sleep(0.1)
        finally:
            if qmp is not None:
                qmp.close()
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait(timeout=3)

        serial = open(serial_path, "rb").read().decode("utf-8", errors="replace") if os.path.exists(serial_path) else ""
        if keep_log:
            open(keep_log, "w", encoding="utf-8").write(serial)

        elapsed = time.time() - t0
        print(f"[TEST] QEMU finished in {elapsed:.1f}s (done_seen={done_seen}, inspected={inspected})", flush=True)
        for line in serial.splitlines():
            if any(k in line for k in ("[PCACHE-RECLAIM-TEST]", "memory fault", "mmap fail", "FATAL", "PANIC")):
                print("  " + line)

        if inspected:
            print(
                f"[QMP] ls_pc[0..3].in_irq={qmp_in_irq} "
                f"st_objects={qmp_objects} st_evictions={qmp_evictions} "
                f"pc_slot_reclaim_hand={qmp_hand}",
                flush=True,
            )

        failures: list[str] = []
        if "KERNEL PANIC" in serial:
            failures.append("KERNEL PANIC observed")
        if "memory fault" in serial:
            failures.append("user memory fault observed (likely #! script executed as native code)")

        ms = re.search(
            r"\[PCACHE-RECLAIM-TEST\] STRESS_DONE ok=(\d+) fail=(\d+) first_err=(-?\d+) first_idx=(-?\d+)",
            serial,
        )
        if not ms:
            failures.append("missing STRESS_DONE line")
        else:
            ok_n, fail_n, first_err, first_idx = map(int, ms.groups())
            if ok_n != num_files or fail_n != 0:
                failures.append(
                    f"stress failed: ok={ok_n}/{num_files} fail={fail_n} "
                    f"first_err={first_err} first_idx={first_idx}"
                )

        if "[PCACHE-RECLAIM-TEST] SHEBANG OK" not in serial:
            failures.append("post-reclaim #!/bin/bash script did not run")
        msh = re.search(r"\[PCACHE-RECLAIM-TEST\] SHEBANG_WAIT rc=(-?\d+)", serial)
        if not msh or int(msh.group(1)) != 0:
            failures.append(f"post-reclaim shebang wait rc={msh.group(1) if msh else 'missing'} (want 0)")

        if not inspected or qmp_in_irq is None:
            failures.append("QMP idle inspection did not run")
        else:
            if any(v != 0 for v in qmp_in_irq):
                failures.append(f"idle CPUs stuck with in_irq!=0: {qmp_in_irq}")
            if qmp_evictions <= 0:
                failures.append(f"st_evictions == {qmp_evictions} (want > 0)")
            if qmp_hand <= 0:
                failures.append(f"pc_slot_reclaim_hand == {qmp_hand} (want > 0)")
            if qmp_objects > 4096:
                failures.append(f"st_objects == {qmp_objects} (want <= 4096)")

        md = re.search(r"\[PCACHE-RECLAIM-TEST\] DONE rc=(\d+)", serial)
        if not md or int(md.group(1)) != 0:
            failures.append(f"DONE rc={md.group(1) if md else 'missing'} (want 0)")

        if failures:
            print(f"[FAIL] ({arch}) page-cache reclaim integration test FAILED:")
            for f in failures:
                print("  - " + f)
            return 1

        print(
            f"[PASS] ({arch}) all {num_files} files reclaimed (st_evictions={qmp_evictions}, "
            f"hand={qmp_hand}, idle in_irq={qmp_in_irq}) + post-reclaim #! exec OK!"
        )
        return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="QEMU >4200-file page-cache reclaim integration test")
    ap.add_argument("--arch", choices=["intel", "arm"], default="intel")
    ap.add_argument("--files", type=int, default=4300, help="Unique files to open+mmap+read (>4096)")
    ap.add_argument("--timeout", type=int, default=60, help="QEMU timeout seconds (default 60)")
    ap.add_argument("--skip-build", action="store_true", help="Reuse already-built hobbyos.elf + libc.a")
    ap.add_argument("--log", help="Optional path to save serial log")
    args = ap.parse_args()
    return run_test(args.arch, args.files, args.timeout, args.skip_build, args.log)


if __name__ == "__main__":
    sys.exit(main())
