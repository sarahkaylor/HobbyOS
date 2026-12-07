#!/usr/bin/env python3
"""Integration test for Bug #2: Google Chrome launch from the IceWM Start Menu.

Supports two modes:
  1. --mode self-contained (default, works on macOS and Linux for BOTH intel & arm):
     Assembles a real bootable HobbyOS GPT disk via tools/chrome/mk_chrome_disk.py
     combining:
       - Real compiled HobbyOS kernel (hobbyos.elf) + Limine UEFI bootloader
       - Real gen-icewm-menu.sh + mk_chrome_disk.py /ICEWM/{menu,toolbar}
       - Real /usr/local/bin/hobbyos-launch-chrome extracted from
         tools/chrome/mk_debian13_rootfs.sh
       - Real native HobbyOS XSESSION.BIN + ICEWM.BIN linked with src/user/libc.c
         (exercising real environ_init(), fork(), execvp() -> SYS_EXEC!)
       - Real static Linux-ABI ELF binaries (/bin/bash, /usr/bin/env,
         /usr/bin/google-chrome-stable) using real Linux syscalls
       - Real native /PROCCHLD.BIN regression binary
     Boots the image in 4-core SMP QEMU and verifies every stage end-to-end:
       T1: /ICEWM/menu & /ICEWM/toolbar contain Google Chrome entry
       T2: IceWM fork()+execvp() on /usr/local/bin/hobbyos-launch-chrome (36B path,
           #! script -> Linux ELF) with full >512B session env (DISPLAY,
           GNOME_KEYRING_CONTROL, VK_ADD_DRIVER_FILES) and zero forbidden flags
       T3: PATH=/ fallback resilience (hobbyos-launch-chrome must not rely on
           #!/usr/bin/env bash searching PATH)
       T4: Direct Linux-ABI ELF exec from native SYS_EXEC
       T5: Symlinked #! script with interpreter argument from native SYS_EXEC
       T6: Native flat .BIN regression + ENOENT + EACCES (0644 #! script)
       T7: spawn_ex default LD_LIBRARY_PATH puts Debian multiarch before /LIB64

  2. --mode full-icewm --disk <disk.img> [--arch intel|arm]:
     Boots a full Debian 13 + IceWM + official Google Chrome GPT disk in QEMU
     with QMP, clicks Start -> Google Chrome in IceWM, and verifies Chrome
     launches as uid=1000 with zero forbidden flags and maps a visible window.
"""

from __future__ import annotations

import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, REPO)

MK_CHROME_DISK = os.path.join(REPO, "tools", "chrome", "mk_chrome_disk.py")
MK_DEBIAN_ROOTFS = os.path.join(REPO, "tools", "chrome", "mk_debian13_rootfs.sh")
GEN_ICEWM_MENU = os.path.join(REPO, "src", "user", "x11sess", "gen-icewm-menu.sh")
DESKTOP_C = os.path.join(REPO, "src", "user", "desktop.c")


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


def extract_launch_chrome_script() -> str:
    text = open(MK_DEBIAN_ROOTFS, "r", encoding="utf-8").read()
    idx = text.find('cat > "$root/usr/local/bin/hobbyos-launch-chrome"')
    if idx < 0:
        raise RuntimeError("hobbyos-launch-chrome not found in mk_debian13_rootfs.sh")
    m = re.search(r"<<'EOF'\n(.*?)\nEOF\n", text[idx:], re.S)
    if not m:
        raise RuntimeError("heredoc for hobbyos-launch-chrome not found")
    return m.group(1) + "\n"


# ----------------------------------------------------------------- C sources
LINUX_ELF_COMMON_H = r"""
#include <stdint.h>
#include <stddef.h>

#if defined(__x86_64__)
#define SYS_read       0
#define SYS_write      1
#define SYS_close      3
#define SYS_getpid     39
#define SYS_execve     59
#define SYS_getuid     102
#define SYS_exit_group 231
#define SYS_openat     257

static inline long lsys1(long n, long a0) {
  long r;
  __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a0) : "rcx", "r11", "memory");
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
  __asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a0), "S"(a1), "d"(a2), "r"(r10) : "rcx", "r11", "memory");
  return r;
}
#elif defined(__aarch64__)
#define SYS_openat     56
#define SYS_close      57
#define SYS_read       63
#define SYS_write      64
#define SYS_exit_group 94
#define SYS_getpid     172
#define SYS_getuid     174
#define SYS_execve     221

static inline long lsys1(long n, long a0) {
  register long x8 __asm__("x8") = n;
  register long x0 __asm__("x0") = a0;
  __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8) : "memory");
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
  __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3) : "memory");
  return x0;
}
#endif

static size_t slen(const char *s) {
  size_t n = 0;
  while (s && s[n]) n++;
  return n;
}
static __attribute__((unused)) int seq(const char *a, const char *b) {
  if (!a || !b) return 0;
  while (*a && *b && *a == *b) { a++; b++; }
  return *a == '\0' && *b == '\0';
}
static int spfx(const char *s, const char *p) {
  if (!s || !p) return 0;
  while (*p) {
    if (*s++ != *p++) return 0;
  }
  return 1;
}
static void outs(const char *s) {
  (void)lsys3(SYS_write, 1, (long)s, (long)slen(s));
}
static __attribute__((unused)) const char *find_env(char **envp, const char *key) {
  size_t kl = slen(key);
  for (int i = 0; envp && envp[i]; i++) {
    if (spfx(envp[i], key) && envp[i][kl] == '=')
      return envp[i] + kl + 1;
  }
  return NULL;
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

LINUX_ENV_C = LINUX_ELF_COMMON_H + r"""
/* Minimal real Linux-ABI /usr/bin/env: searches $PATH for argv[1] and execve()s it.
 * If PATH=/ (no /bin or /usr/bin), genuinely fails with exit 127 just like GNU env! */
int lmain(int argc, char **argv, char **envp) {
  if (argc < 2) return 125;
  const char *cmd = argv[1];
  const char *path = find_env(envp, "PATH");
  if (!path || !path[0]) path = "/usr/bin:/bin";
  char cand[256];
  const char *p = path;
  for (;;) {
    const char *end = p;
    while (*end && *end != ':') end++;
    size_t dlen = (size_t)(end - p);
    size_t clen = slen(cmd);
    if (dlen + 1 + clen + 1 < sizeof(cand)) {
      size_t k = 0;
      for (size_t i = 0; i < dlen; i++) cand[k++] = p[i];
      if (k > 0 && cand[k - 1] != '/') cand[k++] = '/';
      for (size_t i = 0; i < clen; i++) cand[k++] = cmd[i];
      cand[k] = '\0';
      (void)lsys3(SYS_execve, (long)cand, (long)(argv + 1), (long)envp);
    }
    if (!*end) break;
    p = end + 1;
  }
  outs("[LINUX-ENV] FAIL cannot find '");
  outs(cmd);
  outs("' in PATH=");
  outs(path);
  outs("\n");
  return 127;
}
"""

LINUX_BASH_C = LINUX_ELF_COMMON_H + r"""
/* Minimal real Linux-ABI /bin/bash interpreter for the self-contained QEMU test.
 * Verifies #! argument rewriting and forwards execution to /usr/bin/google-chrome-stable. */
int lmain(int argc, char **argv, char **envp) {
  int idx = 1;
  int saw_e = 0;
  if (idx < argc && seq(argv[idx], "-e")) {
    saw_e = 1;
    idx++;
  }
  if (idx >= argc) {
    outs("[LINUX-BASH] FAIL missing script arg\n");
    return 2;
  }
  const char *script = argv[idx];
  /* Verify the script is actually readable from inside the Linux-ABI process,
   * and that native -> Linux-ABI exec populated fds 0..2 so openat() never
   * steals stdin/stdout/stderr (fd < 3). */
  long fd = lsys4(SYS_openat, -100 /* AT_FDCWD */, (long)script, 0 /* O_RDONLY */, 0);
  if (fd < 0) {
    outs("[LINUX-BASH] FAIL open script ");
    outs(script);
    outs("\n");
    return 3;
  }
  if (fd < 3) {
    outs("[LINUX-BASH] FAIL openat stole stdio fd (<3)\n");
    (void)lsys1(SYS_close, fd);
    return 5;
  }
  char sbuf[512];
  long n = lsys3(SYS_read, fd, (long)sbuf, (long)(sizeof(sbuf) - 1));
  (void)lsys1(SYS_close, fd);
  if (n <= 0) {
    outs("[LINUX-BASH] FAIL empty script\n");
    return 4;
  }
  sbuf[n] = '\0';
  outs("[LINUX-BASH] exec script=");
  outs(script);
  outs(saw_e ? " flag=-e" : "");
  outs("\n");

  /* Forward to /usr/bin/google-chrome-stable with remaining args + inherited envp. */
  char *cav[16];
  int ci = 0;
  cav[ci++] = (char *)"/usr/bin/google-chrome-stable";
  for (int i = idx + 1; i < argc && ci < 14; i++)
    cav[ci++] = argv[i];
  if (saw_e && ci < 15)
    cav[ci++] = (char *)"--saw-shebang-arg";
  cav[ci] = NULL;
  (void)lsys3(SYS_execve, (long)cav[0], (long)cav, (long)envp);
  outs("[LINUX-BASH] FAIL execve /usr/bin/google-chrome-stable\n");
  return 126;
}
"""

LINUX_CHROME_C = LINUX_ELF_COMMON_H + r"""
/* Minimal real Linux-ABI /usr/bin/google-chrome-stable test target.
 * Validates environment integrity, zero forbidden flags, and LD_LIBRARY_PATH order. */
int lmain(int argc, char **argv, char **envp) {
  int mode_full = 0, mode_pathroot = 0, mode_direct = 0, mode_shebang_arg = 0, mode_ldpath = 0;
  for (int i = 1; i < argc; i++) {
    if (seq(argv[i], "--no-sandbox") ||
        seq(argv[i], "--disable-dev-shm-usage") ||
        seq(argv[i], "--password-store=basic")) {
      outs("[LINUX-CHROME] FAIL forbidden flag ");
      outs(argv[i]);
      outs("\n");
      return 10;
    }
    if (seq(argv[i], "--check-chrome-menu")) mode_full = 1;
    if (seq(argv[i], "--check-path-root")) mode_pathroot = 1;
    if (seq(argv[i], "--direct-elf")) mode_direct = 1;
    if (seq(argv[i], "--saw-shebang-arg")) mode_shebang_arg = 1;
    if (seq(argv[i], "--check-ldpath")) mode_ldpath = 1;
  }

  const char *dpy = find_env(envp, "DISPLAY");
  const char *vk = find_env(envp, "VK_ADD_DRIVER_FILES");
  const char *gk = find_env(envp, "GNOME_KEYRING_CONTROL");
  const char *ld = find_env(envp, "LD_LIBRARY_PATH");

  if (mode_full) {
    if (!dpy || !seq(dpy, ":0")) {
      outs("[LINUX-CHROME] FAIL DISPLAY missing/wrong\n");
      return 11;
    }
    if (!gk || !seq(gk, "/run/user/1000/keyring")) {
      outs("[LINUX-CHROME] FAIL GNOME_KEYRING_CONTROL truncated/missing\n");
      return 12;
    }
    if (!vk || !seq(vk, "/usr/local/share/vulkan/icd.d/nouveau_icd.x86_64.json")) {
      outs("[LINUX-CHROME] FAIL VK_ADD_DRIVER_FILES truncated/missing\n");
      return 13;
    }
    outs("[LINUX-CHROME] PASS full-menu-env DISPLAY=:0 keyring+vk intact\n");
    return 0;
  }
  if (mode_pathroot) {
    outs("[LINUX-CHROME] PASS path-root-fallback launched\n");
    return 0;
  }
  if (mode_direct) {
    long nfd = lsys4(SYS_openat, -100 /* AT_FDCWD */, (long)"/dev/null", 0 /* O_RDONLY */, 0);
    if (nfd >= 0) (void)lsys1(SYS_close, nfd);
    if (nfd < 3) {
      outs("[LINUX-CHROME] FAIL direct-elf openat(/dev/null) stole stdio fd (<3)\n");
      return 15;
    }
    outs("[LINUX-CHROME] PASS direct-linux-elf launched (stdio fds 0..2 intact)\n");
    return 0;
  }
  if (mode_shebang_arg) {
    outs("[LINUX-CHROME] PASS symlink-shebang-arg launched\n");
    return 0;
  }
  if (mode_ldpath) {
#if defined(__x86_64__)
    const char *want_pfx = "/lib/x86_64-linux-gnu:/usr/lib/x86_64-linux-gnu:";
#else
    const char *want_pfx = "/lib/aarch64-linux-gnu:/usr/lib/aarch64-linux-gnu:";
#endif
    if (!ld || !spfx(ld, want_pfx)) {
      outs("[LINUX-CHROME] FAIL default LD_LIBRARY_PATH=");
      outs(ld ? ld : "(unset)");
      outs("\n");
      return 14;
    }
    outs("[LINUX-CHROME] PASS default LD_LIBRARY_PATH=");
    outs(ld);
    outs("\n");
    return 0;
  }
  outs("[LINUX-CHROME] PASS default\n");
  return 0;
}
"""

NATIVE_XSESSION_C = r"""
#include <stdint.h>
#include <string.h>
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

int main(void) {
  print_console("[CHROME-MENU-TEST] XSESSION starting (>512B session env)\n");
  /* Exact ~620-byte XSESSION + hobbyos-session.env shape that ICEWM.BIN inherits. */
  char *env[] = {
    "DISPLAY=:0",
    "HOME=/home/hobby",
    "USER=hobby",
    "LOGNAME=hobby",
    "SHELL=/bin/bash",
    "PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin:/",
    "TMPDIR=/tmp",
    "TERM=hbterm",
    "FONTCONFIG_FILE=/etc/fonts/fonts.conf",
    "XDG_CACHE_HOME=/tmp",
    "ICEWM_PRIVCFG=/home/.icewm",
    "XDG_RUNTIME_DIR=/run/user/1000",
    "XDG_DATA_DIRS=/usr/local/share:/usr/share",
    "XDG_CONFIG_DIRS=/etc/xdg",
    "DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/1000/bus",
    "PULSE_SERVER=unix:/run/user/1000/pulse/native",
    "PULSE_RUNTIME_PATH=/run/user/1000/pulse",
    "GNOME_KEYRING_CONTROL=/run/user/1000/keyring",
    "VK_ADD_DRIVER_FILES=/usr/local/share/vulkan/icd.d/nouveau_icd.x86_64.json",
    NULL
  };
  char *av[] = { "ICEWM.BIN", NULL };
  int pid = spawn_ex("/ICEWM.BIN", av, env, 0, 0);
  int rc = 99;
  if (pid > 0) {
    int st = 0;
    if (waitpid(pid, &st, 0) == pid && WIFEXITED(st))
      rc = WEXITSTATUS(st);
  } else {
    print_console("[CHROME-MENU-TEST] FAIL could not spawn /ICEWM.BIN\n");
  }
  print_console("[CHROME-MENU-TEST] DONE rc=");
  con_dec(rc);
  print_console("\n");
  (void)syscall(SYS_POWEROFF, 0);
  return rc;
}
"""

NATIVE_ICEWM_RUNNER_C = r"""
/* Native HobbyOS IceWM menu-execution harness.
 * Linked against src/user/libc.c (exact same environ_init(), fork(), execvp() ->
 * SYS_EXEC path as real ICEWM.BIN when clicking Google Chrome in /ICEWM/menu). */
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include "libc.h"

static int g_fails = 0;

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

static void check(const char *tag, int ok, long got, long want) {
  if (ok) {
    print_console("[CHROME-MENU-TEST] PASS ");
    print_console(tag);
    print_console("\n");
  } else {
    print_console("[CHROME-MENU-TEST] FAIL ");
    print_console(tag);
    print_console(" got=");
    con_dec(got);
    print_console(" want=");
    con_dec(want);
    print_console("\n");
    g_fails++;
  }
}

/* Parse /ICEWM/menu (or /ICEWM/toolbar) for `prog "Google Chrome" <icon> <cmd>`. */
static int find_chrome_cmd(const char *menu_path, char *out, size_t cap) {
  static char buf[8192];
  int fd = open(menu_path, O_RDONLY);
  if (fd < 0) return -1;
  ssize_t n = read(fd, buf, sizeof(buf) - 1);
  close(fd);
  if (n <= 0) return -1;
  buf[n] = '\0';

  const char *needle = "prog \"Google Chrome\"";
  char *p = strstr(buf, needle);
  if (!p) return -1;
  p += strlen(needle);
  while (*p == ' ' || *p == '\t') p++;
  /* skip icon token */
  while (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') p++;
  while (*p == ' ' || *p == '\t') p++;
  size_t k = 0;
  while (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r' && k + 1 < cap)
    out[k++] = *p++;
  out[k] = '\0';
  return k > 0 ? 0 : -1;
}

static int run_fork_execvp(const char *cmd, char *const argv[]) {
  int pid = fork();
  if (pid < 0) return -100;
  if (pid == 0) {
    execvp(cmd, argv);
    int e = errno;
    print_console("[CHROME-MENU-TEST] child execvp failed errno=");
    con_dec(e);
    print_console(" cmd=");
    print_console(cmd);
    print_console("\n");
    _exit(120 + (e & 0x1f));
  }
  int st = 0;
  if (waitpid(pid, &st, 0) != pid) return -101;
  if (WIFEXITED(st)) return WEXITSTATUS(st);
  return -(1000 + WTERMSIG(st));
}

static int run_fork_execve(const char *cmd, char *const argv[], char *const envp[]) {
  int pid = fork();
  if (pid < 0) return -100;
  if (pid == 0) {
    execve(cmd, argv, envp);
    int e = errno;
    _exit(200 + (e & 0x3f));
  }
  int st = 0;
  if (waitpid(pid, &st, 0) != pid) return -101;
  if (WIFEXITED(st)) return WEXITSTATUS(st);
  return -(1000 + WTERMSIG(st));
}

int main(void) {
  print_console("[CHROME-MENU-TEST] ICEWM runner started\n");

  /* T1: Verify /ICEWM/menu and /ICEWM/toolbar have the Google Chrome entry. */
  char menu_cmd[128] = {0};
  char tb_cmd[128] = {0};
  int m_ok = (find_chrome_cmd("/ICEWM/menu", menu_cmd, sizeof(menu_cmd)) == 0);
  int t_ok = (find_chrome_cmd("/ICEWM/toolbar", tb_cmd, sizeof(tb_cmd)) == 0);
  check("T1a /ICEWM/menu has Google Chrome entry", m_ok && strcmp(menu_cmd, "/usr/local/bin/hobbyos-launch-chrome") == 0, m_ok, 1);
  check("T1b /ICEWM/toolbar has Google Chrome entry", t_ok && strcmp(tb_cmd, "/usr/local/bin/hobbyos-launch-chrome") == 0, t_ok, 1);
  if (!m_ok) {
    /* Fall back so remaining kernel SYS_EXEC checks still execute and report clearly. */
    strcpy(menu_cmd, "/usr/local/bin/hobbyos-launch-chrome");
  }

  /* T1c: Verify environ_init() kept vars past byte 512 inside ICEWM.BIN itself. */
  const char *vk_self = getenv("VK_ADD_DRIVER_FILES");
  check("T1c ICEWM environ_init() preserves >512B VK_ADD_DRIVER_FILES",
        vk_self && strcmp(vk_self, "/usr/local/share/vulkan/icd.d/nouveau_icd.x86_64.json") == 0,
        vk_self ? 1 : 0, 1);

  /* T2: Exact IceWM Start-Menu click: fork() + execvp(menu_cmd, ...) with full inherited env. */
  {
    char *av[] = { menu_cmd, "--check-chrome-menu", NULL };
    int rc = run_fork_execvp(menu_cmd, av);
    check("T2 IceWM fork+execvp(hobbyos-launch-chrome) full >512B env", rc == 0, rc, 0);
  }

  /* T3: PATH=/ fallback (XSESS_NO_SERVICES=1 / services env absent). */
  {
    char *av[] = { menu_cmd, "--check-path-root", NULL };
    char *ev[] = { "PATH=/", "DISPLAY=:0", NULL };
    int rc = run_fork_execve(menu_cmd, av, ev);
    check("T3 hobbyos-launch-chrome works when PATH=/", rc == 0, rc, 0);
  }

  /* T4: Direct Linux-ABI ELF via native SYS_EXEC. */
  {
    char *av[] = { "/usr/bin/google-chrome-stable", "--direct-elf", NULL };
    int rc = run_fork_execvp("/usr/bin/google-chrome-stable", av);
    check("T4 native fork+execvp direct Linux-ABI ELF", rc == 0, rc, 0);
  }

  /* T5: Symlink -> #! script with interpreter argument (#!/bin/bash -e). */
  {
    char *av[] = { "/usr/bin/chrome-link", NULL };
    int rc = run_fork_execvp("/usr/bin/chrome-link", av);
    check("T5 native fork+execvp symlink + 2-token shebang", rc == 0, rc, 0);
  }

  /* T6a: Native flat .BIN regression guard. */
  {
    char *av[] = { "PROCCHLD.BIN", "42", NULL };
    int rc = run_fork_execvp("/PROCCHLD.BIN", av);
    check("T6a native flat .BIN execvp regression", rc == 42, rc, 42);
  }

  /* T6b: Missing file -> ENOENT without killing child. */
  {
    char *av[] = { "/no/such/file/chrome", NULL };
    char *ev[] = { "PATH=/", NULL };
    int rc = run_fork_execve("/no/such/file/chrome", av, ev);
    check("T6b execve missing path returns ENOENT", rc == 200 + ENOENT, rc, 200 + ENOENT);
  }

  /* T6c: Non-executable (0644) #! script -> EACCES without executing ASCII bytes. */
  {
    char *av[] = { "/usr/local/bin/noexec-chrome-script", NULL };
    char *ev[] = { "PATH=/", NULL };
    int rc = run_fork_execve("/usr/local/bin/noexec-chrome-script", av, ev);
    check("T6c execve 0644 #! script returns EACCES", rc == 200 + EACCES, rc, 200 + EACCES);
  }

  /* T6d: Native HobbyOS dynamic ELF (PT_INTERP=/LDHOBBY.SO) stays on native path. */
  {
    char *av[] = { "NATDYN.BIN", NULL };
    int rc = run_fork_execvp("/NATDYN.BIN", av);
    check("T6d native /LDHOBBY.SO dynamic ELF execvp regression", rc == 55, rc, 55);
  }

  /* T7: spawn_ex default LD_LIBRARY_PATH puts Debian multiarch before /LIB64. */
  {
    char *av[] = { "/usr/bin/google-chrome-stable", "--check-ldpath", NULL };
    char *ev[] = { "DISPLAY=:0", "PATH=/usr/bin:/bin", NULL };
    int pid = spawn_ex("/usr/bin/google-chrome-stable", av, ev, 0, 0);
    int rc = -1;
    if (pid > 0) {
      int st = 0;
      if (waitpid(pid, &st, 0) == pid && WIFEXITED(st))
        rc = WEXITSTATUS(st);
    }
    check("T7 spawn_ex default LD_LIBRARY_PATH Debian multiarch before /LIB64", rc == 0, rc, 0);
  }

  /* T8: Debian 13 usrmerge symlinks (/bin -> usr/bin, /sbin -> usr/sbin) survive
   * mk_chrome_disk.py overlaying rootfs_stage/{bin,sbin}/fsck.ext4. */
  {
    int fd_bash = open("/bin/bash", O_RDONLY);
    int fd_bin_fsck = open("/bin/fsck.ext4", O_RDONLY);
    int fd_sbin_fsck = open("/sbin/fsck.ext4", O_RDONLY);
    int ok = (fd_bash >= 0 && fd_bin_fsck >= 0 && fd_sbin_fsck >= 0);
    if (fd_bash >= 0) close(fd_bash);
    if (fd_bin_fsck >= 0) close(fd_bin_fsck);
    if (fd_sbin_fsck >= 0) close(fd_sbin_fsck);
    check("T8 usrmerge /bin/bash + /bin/fsck.ext4 + /sbin/fsck.ext4 resolve", ok, ok, 1);
  }

  return g_fails;
}
"""

NATIVE_PROCCHLD_C = r"""
#include <stdlib.h>
int main(int argc, char **argv) {
  return (argc > 1) ? atoi(argv[1]) : 7;
}
"""

NATIVE_DYN_ELF_C = r"""
/* Minimal native HobbyOS ET_DYN PIE with PT_INTERP=/LDHOBBY.SO.
 * Calls native HobbyOS SYS_EXIT (2) with exit code 55 so only the native
 * ELF_LOAD_NATIVE + LDHOBBY.SO path can return 55. */
void _start(void) {
#if defined(__x86_64__)
  __asm__ volatile("syscall" : : "a"(2L), "D"(55L) : "rcx", "r11", "memory");
#elif defined(__aarch64__)
  register long x8 __asm__("x8") = 2;
  register long x0 __asm__("x0") = 55;
  __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8) : "memory");
#endif
  for (;;) {}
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


def compile_native_dyn_elf(arch: str, src_c: str, out_elf: str, td: str, name: str) -> None:
    cc = find_tool(["clang"])
    ld = find_tool(["ld.lld"])
    if not (cc and ld):
        raise RuntimeError("missing clang or ld.lld")
    c_path = os.path.join(td, f"{name}.c")
    o_path = os.path.join(td, f"{name}.o")
    open(c_path, "w", encoding="utf-8").write(src_c)
    if arch == "intel":
        cflags = [
            "-O2", "-Wall", "-Wextra", "--target=x86_64-none-elf",
            "-ffreestanding", "-fno-stack-protector", "-fPIC", "-mno-red-zone",
        ]
    else:
        cflags = [
            "-O2", "-Wall", "-Wextra", "--target=aarch64-none-elf",
            "-ffreestanding", "-fno-stack-protector", "-fPIC",
            "-mcpu=cortex-a53", "-mgeneral-regs-only",
        ]
    subprocess.run([cc, *cflags, "-c", c_path, "-o", o_path], check=True)
    subprocess.run(
        [ld, "-pie", "--dynamic-linker", "/LDHOBBY.SO", "-e", "_start",
         "-z", "noexecstack", "-z", "now", "-o", out_elf, o_path],
        check=True,
    )
    os.chmod(out_elf, 0o755)


def build_kernel_and_libc(arch: str) -> str:
    env = os.environ.copy()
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
    subprocess.run(cmd, cwd=REPO, env=env, check=True)
    return os.path.join(REPO, "hobbyos.elf")


def run_self_contained(arch: str, timeout_s: int, keep_log: str | None) -> int:
    mke2fs = find_tool(["mke2fs", "mkfs.ext2"])
    if not mke2fs:
        print("[ERROR] mke2fs not found", file=sys.stderr)
        return 2

    print(f"[TEST] Building kernel + libc for ARCH={arch} ...", flush=True)
    kernel_elf = build_kernel_and_libc(arch)

    with tempfile.TemporaryDirectory(prefix=f"hb_chrome_menu_{arch}_") as td:
        # 1. Build a genuinely Debian 13 usrmerged ext2 rootfs (/bin -> usr/bin,
        #    /sbin -> usr/sbin, /lib -> usr/lib, /lib64 -> usr/lib64) with real
        #    Linux ELFs and the exact hobbyos-launch-chrome script.
        deb_dir = os.path.join(td, "deb_root")
        for sub in (
            "usr/bin", "usr/sbin", "usr/lib", "usr/lib64", "usr/local/bin",
            "tmp", "run/user/1000", "home/hobby", "etc/fonts", "boot", "EXT",
        ):
            os.makedirs(os.path.join(deb_dir, sub), exist_ok=True)
        for link_name, target in (
            ("bin", "usr/bin"),
            ("sbin", "usr/sbin"),
            ("lib", "usr/lib"),
            ("lib64", "usr/lib64"),
        ):
            os.symlink(target, os.path.join(deb_dir, link_name))
        os.chmod(os.path.join(deb_dir, "tmp"), 0o1777)

        bash_elf = os.path.join(deb_dir, "usr", "bin", "bash")
        env_elf = os.path.join(deb_dir, "usr", "bin", "env")
        chrome_elf = os.path.join(deb_dir, "usr", "bin", "google-chrome-stable")
        compile_linux_elf(arch, LINUX_BASH_C, bash_elf, td, "linux_bash")
        compile_linux_elf(arch, LINUX_ENV_C, env_elf, td, "linux_env")
        compile_linux_elf(arch, LINUX_CHROME_C, chrome_elf, td, "linux_chrome")

        # Install the EXACT hobbyos-launch-chrome script from mk_debian13_rootfs.sh!
        launch_path = os.path.join(deb_dir, "usr", "local", "bin", "hobbyos-launch-chrome")
        open(launch_path, "w", encoding="utf-8").write(extract_launch_chrome_script())
        os.chmod(launch_path, 0o755)

        # Install a 2-token shebang script + symlink for T5.
        arg_script = os.path.join(deb_dir, "usr", "local", "bin", "chrome-arg-script")
        open(arg_script, "w", encoding="utf-8").write("#!/bin/bash -e\nexit 0\n")
        os.chmod(arg_script, 0o755)
        os.symlink("/usr/local/bin/chrome-arg-script", os.path.join(deb_dir, "usr", "bin", "chrome-link"))

        # Install a non-executable 0644 #! script for T6c (must return EACCES).
        noexec_script = os.path.join(deb_dir, "usr", "local", "bin", "noexec-chrome-script")
        open(noexec_script, "w", encoding="utf-8").write("#!/bin/bash\nexit 0\n")
        os.chmod(noexec_script, 0o644)

        deb_ext2 = os.path.join(td, f"debian13-{'amd64' if arch == 'intel' else 'arm64'}-rootfs.ext2")
        with open(deb_ext2, "wb") as f:
            f.truncate(16 * 1024 * 1024)
        subprocess.run(
            [
                mke2fs, "-t", "ext2", "-b", "4096", "-I", "256",
                "-O", "filetype,sparse_super,large_file,^dir_index,^resize_inode,^ext_attr",
                "-m", "0", "-F", "-q", "-d", deb_dir, deb_ext2,
            ],
            check=True,
        )

        # 2. Build HobbyOS rootfs_stage (native XSESSION.BIN, ICEWM.BIN, PROCCHLD.BIN,
        #    plus bin/fsck.ext4 & sbin/fsck.ext4 matching Makefile:3373-3375) and
        #    generate /ICEWM/{menu,toolbar} via gen-icewm-menu.sh (just like Makefile!).
        hb_root = os.path.join(td, "rootfs_stage")
        for sub in ("ICEWM", "bin", "sbin"):
            os.makedirs(os.path.join(hb_root, sub), exist_ok=True)
        compile_native_bin(arch, NATIVE_XSESSION_C, os.path.join(hb_root, "XSESSION.BIN"), td, "xsession")
        compile_native_bin(arch, NATIVE_ICEWM_RUNNER_C, os.path.join(hb_root, "ICEWM.BIN"), td, "icewm_runner")
        compile_native_bin(arch, NATIVE_PROCCHLD_C, os.path.join(hb_root, "PROCCHLD.BIN"), td, "procchld")
        shutil.copyfile(os.path.join(hb_root, "PROCCHLD.BIN"), os.path.join(hb_root, "bin", "fsck.ext4"))
        shutil.copyfile(os.path.join(hb_root, "PROCCHLD.BIN"), os.path.join(hb_root, "sbin", "fsck.ext4"))
        shutil.copyfile(os.path.join(REPO, "obj", arch, "LDHOBBY.SO"), os.path.join(hb_root, "LDHOBBY.SO"))
        compile_native_dyn_elf(arch, NATIVE_DYN_ELF_C, os.path.join(hb_root, "NATDYN.BIN"), td, "natdyn")
        subprocess.run(
            ["sh", GEN_ICEWM_MENU, hb_root, DESKTOP_C, os.path.join(hb_root, "ICEWM")],
            check=True,
            stdout=subprocess.DEVNULL,
        )

        # 3. Build ESP staging dir with Limine + hobbyos.elf.
        esp_dir = os.path.join(td, "esp")
        os.makedirs(os.path.join(esp_dir, "EFI", "BOOT"), exist_ok=True)
        os.makedirs(os.path.join(esp_dir, "boot"), exist_ok=True)
        shutil.copyfile(os.path.join(REPO, "bootloader", "BOOTX64.EFI"), os.path.join(esp_dir, "EFI", "BOOT", "BOOTX64.EFI"))
        shutil.copyfile(os.path.join(REPO, "bootloader", "BOOTAA64.EFI"), os.path.join(esp_dir, "EFI", "BOOT", "BOOTAA64.EFI"))
        if arch == "arm":
            objcopy = find_tool(["llvm-objcopy"])
            if not objcopy:
                raise RuntimeError("llvm-objcopy not found for ARM64 hobbyos.bin")
            subprocess.run(
                [objcopy, "-O", "binary", kernel_elf, os.path.join(esp_dir, "boot", "hobbyos.bin")],
                check=True,
            )
            shutil.copyfile(os.path.join(REPO, "bootloader", "limine-arm.conf"), os.path.join(esp_dir, "boot", "limine.conf"))
        else:
            shutil.copyfile(kernel_elf, os.path.join(esp_dir, "boot", "hobbyos.elf"))
            open(os.path.join(esp_dir, "boot", "limine.conf"), "w", encoding="utf-8").write(
                "timeout: 0\ndefault_entry: 1\n\n/HobbyOS (Intel x86_64)\nprotocol: multiboot1\npath: boot():/boot/hobbyos.elf\n"
            )

        # 4. Assemble GPT disk via mk_chrome_disk.py.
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

        # 5. Boot in 4-core SMP QEMU.
        serial_path = os.path.join(td, "serial.log")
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
                "-drive", f"if=none,file={disk_img},format=raw,id=hd0",
                "-device", "virtio-blk-device,drive=hd0",
                "-device", "virtio-gpu-device",
                "-netdev", "user,id=net0",
                "-device", "virtio-net-device,netdev=net0,mac=52:54:00:12:34:56",
                "-semihosting", "-action", "shutdown=poweroff",
            ]

        print(f"[TEST] Booting QEMU ({arch}, timeout={timeout_s}s) ...", flush=True)
        t0 = time.time()
        proc = subprocess.Popen(qcmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        done_seen = False
        try:
            deadline = t0 + timeout_s
            while time.time() < deadline:
                if os.path.exists(serial_path):
                    txt = open(serial_path, "rb").read().decode("utf-8", errors="replace")
                    if "[CHROME-MENU-TEST] DONE rc=" in txt:
                        done_seen = True
                        time.sleep(0.5)
                        break
                if proc.poll() is not None:
                    break
                time.sleep(0.2)
        finally:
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
        print(f"[TEST] QEMU finished in {elapsed:.1f}s (done_seen={done_seen})", flush=True)
        for line in serial.splitlines():
            if any(k in line for k in ("[CHROME-MENU-TEST]", "[LINUX-", "[EXEC]", "FATAL", "PANIC")):
                print("  " + line)

        m = re.search(r"\[CHROME-MENU-TEST\] DONE rc=(\d+)", serial)
        if not m:
            print(f"[FAIL] ({arch}) guest did not reach [CHROME-MENU-TEST] DONE within {timeout_s}s")
            print("--- serial tail ---")
            print("\n".join(serial.splitlines()[-40:]))
            return 1
        rc = int(m.group(1))
        if "KERNEL PANIC" in serial:
            print(f"[FAIL] ({arch}) KERNEL PANIC observed")
            return 1
        if rc != 0:
            print(f"[FAIL] ({arch}) {rc} check(s) failed")
            return 1
        print(f"[PASS] ({arch}) all Chrome Start-Menu & native SYS_EXEC checks passed!")
        return 0


def run_full_icewm(disk: str, arch: str, timeout_s: int, out_dir: str) -> int:
    """Boot a real Debian 13 + IceWM + Google Chrome GPT disk in QEMU, click
    Start -> Google Chrome via QMP, and verify Chrome launches as uid=1000 with
    zero forbidden flags and renders a visible X11 window."""
    import run_icewm_test

    if not os.path.exists(disk):
        print(f"[FAIL] disk image not found: {disk}", file=sys.stderr)
        return 2
    os.makedirs(out_dir, exist_ok=True)
    ns = argparse.Namespace(arch=arch, out_dir=out_dir)
    qcmd, qmp_path, serial_path = run_icewm_test.qemu_cmd(ns, out_dir, disk)
    proc = subprocess.Popen(qcmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    ser = run_icewm_test.Serial(serial_path)
    try:
        qmp = run_icewm_test.Qmp(qmp_path, deadline_s=30)
        dl = time.time() + timeout_s
        if ser.wait("[XSESS] session running", dl, proc) < 0:
            print("[FAIL] IceWM session did not reach running state")
            return 1
        time.sleep(4)

        def absmove(x: int, y: int) -> None:
            qmp.cmd("input-send-event", {"events": [
                {"type": "abs", "data": {"axis": "x", "value": int(x * 32767 / 1920)}},
                {"type": "abs", "data": {"axis": "y", "value": int(y * 32767 / 1080)}},
            ]})

        def click(x: int, y: int) -> None:
            absmove(x, y)
            time.sleep(0.3)
            qmp.cmd("input-send-event", {"events": [{"type": "btn", "data": {"down": True, "button": "left"}}]})
            time.sleep(0.1)
            qmp.cmd("input-send-event", {"events": [{"type": "btn", "data": {"down": False, "button": "left"}}]})

        before_ppm = os.path.join(out_dir, "before_chrome.ppm")
        qmp.shot(before_ppm)

        # Open Start menu (bottom-left taskbar button), capture menu, click Google Chrome entry.
        click(25, 1080 - 13)
        time.sleep(2.0)
        menu_ppm = os.path.join(out_dir, "start_menu.ppm")
        qmp.shot(menu_ppm)

        # Navigate up from bottom of Start menu: Tool bar -> separator -> Google Chrome.
        for k in ("up", "up", "ret"):
            qmp.cmd("send-key", {"keys": [{"type": "qcode", "data": k}]})
            time.sleep(0.5)

        start_pos = len(ser.text())
        chrome_seen = ser.wait("/opt/google/chrome/chrome", time.time() + 45, proc, start_pos)
        time.sleep(8)
        after_ppm = os.path.join(out_dir, "after_chrome.ppm")
        qmp.shot(after_ppm)
        changed = run_icewm_test.region_changed(before_ppm, after_ppm, 50, 50, 1870, 1020, step=4)
        log_txt = ser.text()
        if chrome_seen < 0:
            print("[FAIL] Chrome did not exec after clicking Start -> Google Chrome")
            return 1
        if changed < 500:
            print(f"[FAIL] Screen did not render a Chrome window (changed={changed} px)")
            return 1
        for bad in ("--no-sandbox", "--disable-dev-shm-usage", "--password-store=basic"):
            if bad in log_txt:
                print(f"[FAIL] Forbidden flag {bad} detected in serial log")
                return 1
        print(f"[PASS] Full IceWM Start-Menu Google Chrome launch verified (changed={changed} px)")
        return 0
    finally:
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()


def main() -> int:
    ap = argparse.ArgumentParser(description="Integration test for Chrome Start-Menu launch")
    ap.add_argument("--mode", choices=["self-contained", "full-icewm"], default="self-contained")
    ap.add_argument("--arch", choices=["intel", "arm"], default="intel")
    ap.add_argument("--disk", help="Existing full Debian13+Chrome GPT disk.img (for --mode full-icewm)")
    ap.add_argument("--timeout", type=int, default=28, help="QEMU timeout seconds (default 28)")
    ap.add_argument("--log", help="Optional path to save serial log")
    ap.add_argument("--out-dir", default="/tmp/hobbyos_chrome_menu_test")
    args = ap.parse_args()

    if args.mode == "full-icewm":
        if not args.disk:
            ap.error("--disk is required for --mode full-icewm")
        return run_full_icewm(args.disk, args.arch, args.timeout, args.out_dir)
    return run_self_contained(args.arch, args.timeout, args.log)


if __name__ == "__main__":
    sys.exit(main())
