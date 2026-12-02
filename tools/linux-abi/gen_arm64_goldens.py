#!/usr/bin/env python3
"""
Generate authoritative AArch64 Linux ABI golden fixtures by compiling against
official Debian 13 (Trixie) arm64 linux-libc-dev + libc6-dev headers using
`clang --target=aarch64-linux-gnu` (Rule 1: numbers are measured, never remembered).

Outputs:
  tests/fixtures/abi/linux_arm64_syscalls.golden
  tests/fixtures/abi/linux_arm64_constants.golden
  tests/fixtures/abi/linux_arm64_layouts.golden

Usage:
  python3 tools/linux-abi/gen_arm64_goldens.py --sysroot /tmp/arm64-trixie-sysroot/root
"""
import argparse
import os
import re
import shutil
import subprocess
import sys

REPO_ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
OUT_DIR = os.path.join(REPO_ROOT, "tests", "fixtures", "abi")

# Every syscall in src/include/linux_syscall.h + Chrome C0/C6 AArch64 surface.
# x86-only legacy syscalls are probed too and expected to be absent (-1).
SYSCALLS = [
    "read", "write", "openat", "close", "fstat", "newfstatat", "lseek",
    "mmap", "mprotect", "munmap", "brk", "ioctl", "pread64", "pwrite64",
    "readv", "writev", "sched_yield", "mremap", "msync", "mincore", "madvise",
    "mlock", "munlock", "dup", "dup3", "pipe2", "nanosleep", "getitimer",
    "setitimer", "timer_create", "timer_settime", "timer_gettime",
    "timer_getoverrun", "timer_delete", "timerfd_create", "timerfd_settime",
    "timerfd_gettime",
    "socket", "connect", "accept", "accept4", "sendto", "recvfrom",
    "sendmsg", "recvmsg", "sendmmsg", "recvmmsg", "shutdown", "bind",
    "listen", "getsockname", "getpeername", "socketpair", "setsockopt",
    "getsockopt",
    "getpid", "clone", "clone3", "execve", "execveat", "exit", "exit_group",
    "wait4", "waitid", "pidfd_open", "kill", "tkill", "tgkill", "uname",
    "fcntl", "flock", "fsync", "fdatasync", "sync_file_range", "truncate",
    "ftruncate", "fallocate", "sendfile", "copy_file_range", "splice", "tee",
    "getcwd", "chdir", "fchdir", "chroot", "mkdirat", "unlinkat", "renameat",
    "renameat2", "linkat", "symlinkat", "readlinkat", "fchmod", "fchmodat",
    "fchmodat2", "fchown", "fchownat", "faccessat", "faccessat2", "umask",
    "utimensat", "gettimeofday", "getrlimit", "setrlimit", "prlimit64",
    "getrusage", "sysinfo", "times",
    "getuid", "getgid", "geteuid", "getegid", "setuid", "setgid",
    "setreuid", "setregid", "setresuid", "getresuid", "setresgid", "getresgid",
    "setfsuid", "setfsgid",
    "getgroups", "setgroups", "capget", "capset", "unshare", "setns", "seccomp",
    "setpgid", "getpgid", "getppid", "setsid", "getsid", "sigaltstack",
    "getpriority", "setpriority", "prctl", "gettid", "set_tid_address",
    "rt_sigaction", "rt_sigprocmask", "rt_sigreturn", "rt_sigpending",
    "rt_sigtimedwait", "rt_sigsuspend", "futex", "set_robust_list",
    "get_robust_list", "sched_setaffinity", "sched_getaffinity",
    "sched_getparam", "sched_setscheduler", "sched_getscheduler",
    "sched_get_priority_max", "sched_get_priority_min", "sched_rr_get_interval",
    "statfs", "fstatfs", "statx", "getdents64", "fadvise64",
    "clock_gettime", "clock_getres", "clock_nanosleep",
    "epoll_create1", "epoll_ctl", "epoll_pwait", "epoll_pwait2",
    "pselect6", "ppoll", "signalfd4", "eventfd2",
    "inotify_init1", "inotify_add_watch", "inotify_rm_watch",
    "preadv", "pwritev", "getcpu", "getrandom", "memfd_create",
    "membarrier", "rseq", "close_range", "process_madvise",
    "shmget", "shmctl", "shmat", "shmdt",
]

X86_ONLY_ABSENT = [
    "open", "stat", "lstat", "poll", "access", "pipe", "select", "dup2",
    "pause", "alarm", "fork", "vfork", "rename", "mkdir", "rmdir", "creat",
    "link", "unlink", "readlink", "chmod", "arch_prctl", "time",
    "epoll_create", "epoll_wait", "signalfd", "eventfd", "getpgrp",
]

CONSTANTS = [
    ("O_RDONLY", "O_RDONLY"),
    ("O_WRONLY", "O_WRONLY"),
    ("O_RDWR", "O_RDWR"),
    ("O_CREAT", "O_CREAT"),
    ("O_EXCL", "O_EXCL"),
    ("O_TRUNC", "O_TRUNC"),
    ("O_APPEND", "O_APPEND"),
    ("O_NONBLOCK", "O_NONBLOCK"),
    ("O_DIRECTORY", "O_DIRECTORY"),
    ("O_NOFOLLOW", "O_NOFOLLOW"),
    ("O_DIRECT", "O_DIRECT"),
    ("O_CLOEXEC", "O_CLOEXEC"),
    ("PROT_READ", "PROT_READ"),
    ("PROT_WRITE", "PROT_WRITE"),
    ("PROT_EXEC", "PROT_EXEC"),
    ("MAP_SHARED", "MAP_SHARED"),
    ("MAP_PRIVATE", "MAP_PRIVATE"),
    ("MAP_FIXED", "MAP_FIXED"),
    ("MAP_ANONYMOUS", "MAP_ANONYMOUS"),
    ("SEEK_SET", "SEEK_SET"),
    ("SEEK_CUR", "SEEK_CUR"),
    ("SEEK_END", "SEEK_END"),
    ("CLOCK_REALTIME", "CLOCK_REALTIME"),
    ("CLOCK_MONOTONIC", "CLOCK_MONOTONIC"),
    ("POLLIN", "POLLIN"),
    ("POLLOUT", "POLLOUT"),
    ("POLLERR", "POLLERR"),
    ("POLLHUP", "POLLHUP"),
    ("WNOHANG", "WNOHANG"),
    ("WUNTRACED", "WUNTRACED"),
    ("SIG_BLOCK", "SIG_BLOCK"),
    ("SIG_UNBLOCK", "SIG_UNBLOCK"),
    ("SIG_SETMASK", "SIG_SETMASK"),
    ("TCGETS", "TCGETS"),
    ("TCSETS", "TCSETS"),
    ("TIOCGWINSZ", "TIOCGWINSZ"),
    ("FIONREAD", "FIONREAD"),
    ("FIONBIO", "FIONBIO"),
    ("S_IFMT", "S_IFMT"),
    ("S_IFREG", "S_IFREG"),
    ("S_IFDIR", "S_IFDIR"),
    ("S_IFCHR", "S_IFCHR"),
    ("S_IFBLK", "S_IFBLK"),
    ("S_IFLNK", "S_IFLNK"),
    ("S_IFIFO", "S_IFIFO"),
    ("S_ISUID", "S_ISUID"),
    ("F_DUPFD", "F_DUPFD"),
    ("F_GETFL", "F_GETFL"),
    ("F_SETFL", "F_SETFL"),
    ("F_GETLK", "F_GETLK"),
    ("F_SETLK", "F_SETLK"),
    ("F_SETLKW", "F_SETLKW"),
    ("SIGCHLD", "SIGCHLD"),
    ("SIGSEGV", "SIGSEGV"),
    ("SIGINT", "SIGINT"),
    ("SIGWINCH", "SIGWINCH"),
    ("SIGKILL", "SIGKILL"),
    ("SIGSTOP", "SIGSTOP"),
    ("SA_SIGINFO", "SA_SIGINFO"),
    ("SA_RESTART", "SA_RESTART"),
    ("EPOLLIN", "EPOLLIN"),
    ("EPOLLOUT", "EPOLLOUT"),
    ("EPOLLET", "EPOLLET"),
    ("DT_REG", "DT_REG"),
    ("DT_DIR", "DT_DIR"),
    ("DT_CHR", "DT_CHR"),
    ("RLIMIT_NOFILE", "RLIMIT_NOFILE"),
    ("PR_SET_PDEATHSIG", "PR_SET_PDEATHSIG"),
    ("PR_GET_PDEATHSIG", "PR_GET_PDEATHSIG"),
    ("PR_SET_DUMPABLE", "PR_SET_DUMPABLE"),
    ("PR_GET_DUMPABLE", "PR_GET_DUMPABLE"),
    ("PR_SET_NAME", "PR_SET_NAME"),
    ("PR_GET_NAME", "PR_GET_NAME"),
    ("PRIO_PROCESS", "PRIO_PROCESS"),
    ("PRIO_PGRP", "PRIO_PGRP"),
    ("PRIO_USER", "PRIO_USER"),
    ("AUDIT_ARCH_AARCH64", "AUDIT_ARCH_AARCH64"),
    ("FPSIMD_MAGIC", "FPSIMD_MAGIC"),
    ("ESR_MAGIC", "ESR_MAGIC"),
    ("EXTRA_MAGIC", "EXTRA_MAGIC"),
]

LAYOUTS = [
    ("stat.size", "sizeof(struct stat)"),
    ("stat.st_dev", "offsetof(struct stat, st_dev)"),
    ("stat.st_ino", "offsetof(struct stat, st_ino)"),
    ("stat.st_mode", "offsetof(struct stat, st_mode)"),
    ("stat.st_nlink", "offsetof(struct stat, st_nlink)"),
    ("stat.st_uid", "offsetof(struct stat, st_uid)"),
    ("stat.st_gid", "offsetof(struct stat, st_gid)"),
    ("stat.st_rdev", "offsetof(struct stat, st_rdev)"),
    ("stat.st_size", "offsetof(struct stat, st_size)"),
    ("stat.st_blksize", "offsetof(struct stat, st_blksize)"),
    ("stat.st_blocks", "offsetof(struct stat, st_blocks)"),
    ("stat.st_atim", "offsetof(struct stat, st_atim)"),
    ("stat.st_mtim", "offsetof(struct stat, st_mtim)"),
    ("stat.st_ctim", "offsetof(struct stat, st_ctim)"),
    ("statx.size", "sizeof(struct statx)"),
    ("statx.stx_mask", "offsetof(struct statx, stx_mask)"),
    ("statx.stx_size", "offsetof(struct statx, stx_size)"),
    ("statx.stx_mode", "offsetof(struct statx, stx_mode)"),
    ("sigaction.size", "sizeof(struct sigaction)"),
    ("sigaction.sa_handler", "offsetof(struct sigaction, sa_handler)"),
    ("sigaction.sa_mask", "offsetof(struct sigaction, sa_mask)"),
    ("sigaction.sa_flags", "offsetof(struct sigaction, sa_flags)"),
    ("sigaction.sa_restorer", "offsetof(struct sigaction, sa_restorer)"),
    ("ucontext.size", "sizeof(ucontext_t)"),
    ("ucontext.uc_flags", "offsetof(ucontext_t, uc_flags)"),
    ("ucontext.uc_link", "offsetof(ucontext_t, uc_link)"),
    ("ucontext.uc_stack", "offsetof(ucontext_t, uc_stack)"),
    ("ucontext.uc_sigmask", "offsetof(ucontext_t, uc_sigmask)"),
    ("ucontext.uc_mcontext", "offsetof(ucontext_t, uc_mcontext)"),
    ("mcontext.size", "sizeof(mcontext_t)"),
    ("mcontext.fault_address", "offsetof(mcontext_t, fault_address)"),
    ("mcontext.regs", "offsetof(mcontext_t, regs)"),
    ("mcontext.sp", "offsetof(mcontext_t, sp)"),
    ("mcontext.pc", "offsetof(mcontext_t, pc)"),
    ("mcontext.pstate", "offsetof(mcontext_t, pstate)"),
    ("mcontext.__reserved", "offsetof(mcontext_t, __reserved)"),
    ("fpsimd_context.size", "sizeof(struct fpsimd_context)"),
    ("fpsimd_context.head", "offsetof(struct fpsimd_context, head)"),
    ("fpsimd_context.fpsr", "offsetof(struct fpsimd_context, fpsr)"),
    ("fpsimd_context.fpcr", "offsetof(struct fpsimd_context, fpcr)"),
    ("fpsimd_context.vregs", "offsetof(struct fpsimd_context, vregs)"),
    ("stack.size", "sizeof(stack_t)"),
    ("termios.size", "sizeof(struct termios)"),
    ("termios.c_iflag", "offsetof(struct termios, c_iflag)"),
    ("termios.c_oflag", "offsetof(struct termios, c_oflag)"),
    ("termios.c_cflag", "offsetof(struct termios, c_cflag)"),
    ("termios.c_lflag", "offsetof(struct termios, c_lflag)"),
    ("termios.c_line", "offsetof(struct termios, c_line)"),
    ("termios.c_cc", "offsetof(struct termios, c_cc)"),
    ("termios.c_ispeed", "offsetof(struct termios, c_ispeed)"),
    ("termios.c_ospeed", "offsetof(struct termios, c_ospeed)"),
    ("winsize.size", "sizeof(struct winsize)"),
    ("winsize.ws_row", "offsetof(struct winsize, ws_row)"),
    ("winsize.ws_col", "offsetof(struct winsize, ws_col)"),
    ("winsize.ws_xpixel", "offsetof(struct winsize, ws_xpixel)"),
    ("winsize.ws_ypixel", "offsetof(struct winsize, ws_ypixel)"),
    ("epoll_event.size", "sizeof(struct epoll_event)"),
    ("epoll_event.events", "offsetof(struct epoll_event, events)"),
    ("epoll_event.data", "offsetof(struct epoll_event, data)"),
    ("pollfd.size", "sizeof(struct pollfd)"),
    ("pollfd.fd", "offsetof(struct pollfd, fd)"),
    ("pollfd.events", "offsetof(struct pollfd, events)"),
    ("pollfd.revents", "offsetof(struct pollfd, revents)"),
    ("iovec.size", "sizeof(struct iovec)"),
    ("iovec.iov_base", "offsetof(struct iovec, iov_base)"),
    ("iovec.iov_len", "offsetof(struct iovec, iov_len)"),
    ("timespec.size", "sizeof(struct timespec)"),
    ("timespec.tv_sec", "offsetof(struct timespec, tv_sec)"),
    ("timespec.tv_nsec", "offsetof(struct timespec, tv_nsec)"),
    ("timeval.size", "sizeof(struct timeval)"),
    ("timeval.tv_sec", "offsetof(struct timeval, tv_sec)"),
    ("timeval.tv_usec", "offsetof(struct timeval, tv_usec)"),
    ("dirent64.size", "sizeof(struct dirent64)"),
    ("dirent64.d_ino", "offsetof(struct dirent64, d_ino)"),
    ("dirent64.d_off", "offsetof(struct dirent64, d_off)"),
    ("dirent64.d_reclen", "offsetof(struct dirent64, d_reclen)"),
    ("dirent64.d_type", "offsetof(struct dirent64, d_type)"),
    ("dirent64.d_name", "offsetof(struct dirent64, d_name)"),
    ("dirent.size", "sizeof(struct dirent)"),
    ("dirent.d_ino", "offsetof(struct dirent, d_ino)"),
    ("dirent.d_off", "offsetof(struct dirent, d_off)"),
    ("dirent.d_reclen", "offsetof(struct dirent, d_reclen)"),
    ("dirent.d_type", "offsetof(struct dirent, d_type)"),
    ("dirent.d_name", "offsetof(struct dirent, d_name)"),
    ("rlimit.size", "sizeof(struct rlimit)"),
    ("rlimit.rlim_cur", "offsetof(struct rlimit, rlim_cur)"),
    ("rlimit.rlim_max", "offsetof(struct rlimit, rlim_max)"),
    ("rusage.size", "sizeof(struct rusage)"),
    ("itimerval.size", "sizeof(struct itimerval)"),
    ("itimerval.it_interval", "offsetof(struct itimerval, it_interval)"),
    ("itimerval.it_value", "offsetof(struct itimerval, it_value)"),
    ("sysinfo.size", "sizeof(struct sysinfo)"),
    ("utsname.size", "sizeof(struct utsname)"),
    ("utsname.sysname", "offsetof(struct utsname, sysname)"),
    ("utsname.nodename", "offsetof(struct utsname, nodename)"),
    ("utsname.release", "offsetof(struct utsname, release)"),
    ("utsname.version", "offsetof(struct utsname, version)"),
    ("utsname.machine", "offsetof(struct utsname, machine)"),
    ("utsname.domainname", "offsetof(struct utsname, domainname)"),
    ("flock.size", "sizeof(struct flock)"),
    ("flock.l_type", "offsetof(struct flock, l_type)"),
    ("flock.l_whence", "offsetof(struct flock, l_whence)"),
    ("flock.l_start", "offsetof(struct flock, l_start)"),
    ("flock.l_len", "offsetof(struct flock, l_len)"),
    ("flock.l_pid", "offsetof(struct flock, l_pid)"),
    ("timezone.size", "sizeof(struct timezone)"),
    ("timezone.tz_minuteswest", "offsetof(struct timezone, tz_minuteswest)"),
    ("timezone.tz_dsttime", "offsetof(struct timezone, tz_dsttime)"),
]


def find_clang():
    for cand in ("/opt/homebrew/opt/llvm/bin/clang", shutil.which("clang")):
        if cand and os.path.exists(cand):
            return cand
    raise SystemExit("clang not found")


def eval_expressions(clang, sysroot, items):
    """Evaluate C integer constant expressions for aarch64-linux-gnu via clang -S."""
    inc_arm = os.path.join(sysroot, "usr/include/aarch64-linux-gnu")
    inc_gen = os.path.join(sysroot, "usr/include")
    lines = [
        "#define _GNU_SOURCE",
        "#include <stddef.h>",
        "#include <stdint.h>",
        "#include <asm/unistd.h>",
        "#include <fcntl.h>",
        "#include <sys/mman.h>",
        "#include <sys/stat.h>",
        "#include <sys/ioctl.h>",
        "#include <sys/epoll.h>",
        "#include <sys/poll.h>",
        "#include <sys/uio.h>",
        "#include <sys/time.h>",
        "#include <sys/resource.h>",
        "#include <sys/sysinfo.h>",
        "#include <sys/utsname.h>",
        "#include <sys/wait.h>",
        "#include <sys/prctl.h>",
        "#include <termios.h>",
        "#include <dirent.h>",
        "#include <signal.h>",
        "#include <ucontext.h>",
        "#include <time.h>",
        "#include <unistd.h>",
        "#include <linux/audit.h>",
        "#include <asm/sigcontext.h>",
    ]
    for idx, (label, expr) in enumerate(items):
        lines.append(f"const int64_t val_{idx} = (int64_t)({expr});")
    src = "\n".join(lines) + "\n"
    p = subprocess.run(
        [clang, "--target=aarch64-linux-gnu", "-O1", "-S", "-o", "-",
         "-isystem", inc_arm, "-isystem", inc_gen, "-x", "c", "-"],
        input=src.encode(), stdout=subprocess.PIPE, stderr=subprocess.PIPE
    )
    if p.returncode != 0:
        sys.stderr.write(p.stderr.decode("utf-8", "replace"))
        raise SystemExit(f"clang failed with rc={p.returncode}")
    asm = p.stdout.decode("utf-8", "replace")
    out = {}
    cur_idx = None
    for line in asm.splitlines():
        m = re.match(r"^val_(\d+):$", line.strip())
        if m:
            cur_idx = int(m.group(1))
            continue
        if cur_idx is not None:
            m2 = re.match(r"^\.(?:xword|quad)\s+(-?\d+|0x[0-9a-fA-F]+)", line.strip())
            if m2:
                out[items[cur_idx][0]] = int(m2.group(1), 0)
                cur_idx = None
            elif line.strip().startswith(".zero"):
                out[items[cur_idx][0]] = 0
                cur_idx = None
    assert len(out) == len(items), f"parsed {len(out)}/{len(items)} items"
    return out


def eval_syscalls(clang, sysroot, names):
    inc_arm = os.path.join(sysroot, "usr/include/aarch64-linux-gnu")
    inc_gen = os.path.join(sysroot, "usr/include")
    lines = ["#include <asm/unistd.h>", "#include <stdint.h>"]
    for idx, name in enumerate(names):
        lines.append(f"#ifdef __NR_{name}")
        lines.append(f"const int64_t val_{idx} = (int64_t)(__NR_{name});")
        lines.append("#else")
        lines.append(f"const int64_t val_{idx} = -1;")
        lines.append("#endif")
    p = subprocess.run(
        [clang, "--target=aarch64-linux-gnu", "-O1", "-S", "-o", "-",
         "-isystem", inc_arm, "-isystem", inc_gen, "-x", "c", "-"],
        input=("\n".join(lines) + "\n").encode(), stdout=subprocess.PIPE, stderr=subprocess.PIPE
    )
    if p.returncode != 0:
        sys.stderr.write(p.stderr.decode("utf-8", "replace"))
        raise SystemExit(f"clang failed with rc={p.returncode}")
    asm = p.stdout.decode("utf-8", "replace")
    out = {}
    cur_idx = None
    for line in asm.splitlines():
        m = re.match(r"^val_(\d+):$", line.strip())
        if m:
            cur_idx = int(m.group(1))
            continue
        if cur_idx is not None:
            m2 = re.match(r"^\.(?:xword|quad)\s+(-?\d+|0x[0-9a-fA-F]+)", line.strip())
            if m2:
                out[names[cur_idx]] = int(m2.group(1), 0)
                cur_idx = None
            elif line.strip().startswith(".zero"):
                out[names[cur_idx]] = 0
                cur_idx = None
    assert len(out) == len(names), f"parsed {len(out)}/{len(names)} syscalls"
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--sysroot", default="/tmp/arm64-trixie-sysroot/root")
    ap.add_argument("--header-src", default="Debian 13 Trixie arm64 (linux-libc-dev 6.12.107-1, libc6-dev 2.41-12+deb13u5)")
    args = ap.parse_args()
    clang = find_clang()

    sc = eval_syscalls(clang, args.sysroot, SYSCALLS + X86_ONLY_ABSENT)
    for absent in X86_ONLY_ABSENT:
        assert sc[absent] == -1, f"expected {absent} absent on arm64, got {sc[absent]}"
    for present in SYSCALLS:
        assert sc[present] >= 0, f"expected {present} present on arm64, got {sc[present]}"

    consts = eval_expressions(clang, args.sysroot, CONSTANTS)
    layouts = eval_expressions(clang, args.sysroot, LAYOUTS)

    os.makedirs(OUT_DIR, exist_ok=True)

    # 1. syscalls golden (sorted by syscall number, then absent x86-only marked -1)
    sc_path = os.path.join(OUT_DIR, "linux_arm64_syscalls.golden")
    with open(sc_path, "w") as f:
        f.write(f"# generated by tools/linux-abi/gen_arm64_goldens.py from {args.header_src}\n")
        f.write("# Measured via clang --target=aarch64-linux-gnu; never hand-edit.\n")
        for name, val in sorted(((n, sc[n]) for n in SYSCALLS), key=lambda kv: (kv[1], kv[0])):
            f.write(f"{name} {val}\n")
        for name in sorted(X86_ONLY_ABSENT):
            f.write(f"{name} -1\n")

    # 2. constants golden
    c_path = os.path.join(OUT_DIR, "linux_arm64_constants.golden")
    with open(c_path, "w") as f:
        f.write(f"# generated by tools/linux-abi/gen_arm64_goldens.py from {args.header_src}\n")
        f.write("# Measured via clang --target=aarch64-linux-gnu; never hand-edit.\n")
        for name, _ in CONSTANTS:
            f.write(f"{name} {consts[name]}\n")

    # 3. layouts golden (sorted alphabetically like linux_layouts.golden)
    l_path = os.path.join(OUT_DIR, "linux_arm64_layouts.golden")
    with open(l_path, "w") as f:
        f.write(f"# generated by tools/linux-abi/gen_arm64_goldens.py from {args.header_src}\n")
        f.write("# Measured via clang --target=aarch64-linux-gnu; never hand-edit.\n")
        for name in sorted(layouts.keys()):
            f.write(f"{name} {layouts[name]}\n")

    print(f"Wrote {sc_path} ({len(SYSCALLS)} present + {len(X86_ONLY_ABSENT)} absent)")
    print(f"Wrote {c_path} ({len(CONSTANTS)} constants)")
    print(f"Wrote {l_path} ({len(LAYOUTS)} layout metrics)")


if __name__ == "__main__":
    main()
