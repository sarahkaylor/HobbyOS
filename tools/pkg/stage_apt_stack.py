#!/usr/bin/env python3
"""Overlay a minimal Debian 13 apt/dpkg runtime into a HobbyOS rootfs stage.

The native HobbyOS rootfs ships flat binaries, not a Linux userland, so apt and
dpkg are unavailable until a Linux-ABI runtime is staged beside them.  This
tool extracts a curated closure of Debian packages from a Debian 13 rootfs
ext2 image (read-only, via debugfs) and writes the HobbyOS archive apt config
into a staging root such as obj/arm/rootfs_stage.

Usage:
    python3 tools/pkg/stage_apt_stack.py --root obj/arm/rootfs_stage --arch arm
    python3 tools/pkg/stage_apt_stack.py --root /tmp/aptstack-test \
        --arch arm64 --rootfs-image /tmp/d13-arm64.ext2
"""

from __future__ import annotations

import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

DEFAULT_REPO_URL = "http://192.168.0.30/hobbyos"

# Canonical HobbyOS default PATH.  Keep in sync with
# src/user_include/hobbyos_path.h; tools/host/default_path_test.py asserts it.
HOBBYOS_DEFAULT_PATH = (
    "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin:/APPS:/TOOLS:/"
)

PROFILE_D_TEXT = f"""# HobbyOS default PATH for login shells (sourced by /etc/profile).
# Keep in sync with src/user_include/hobbyos_path.h.
export PATH="{HOBBYOS_DEFAULT_PATH}"
"""

PROFILE_TEXT = """# /etc/profile: system-wide defaults for login shells on the HobbyOS
# Linux-ABI rootfs.  Sources /etc/profile.d/*.sh (including the HobbyOS
# default PATH).
if [ -d /etc/profile.d ]; then
  for _hb_profile in /etc/profile.d/*.sh; do
    [ -r "$_hb_profile" ] && . "$_hb_profile"
  done
  unset _hb_profile
fi
"""

BASH_BASHRC_TEXT = f"""# /etc/bash.bashrc: interactive bash defaults for HobbyOS.
# Bash fills in a compiled-in PATH when the caller passed none; give
# interactive shells the canonical HobbyOS default unless the caller
# already has the HobbyOS native directories on PATH.
case ":${{PATH:-}}:" in
  *:/APPS:/TOOLS:/:*) ;;
  *) PATH="{HOBBYOS_DEFAULT_PATH}" ;;
esac
export PATH
"""

# HobbyOS arch names -> (Debian architecture, multiarch triple).
ARCH_INFO = {
    "arm": ("arm64", "aarch64-linux-gnu"),
    "arm64": ("arm64", "aarch64-linux-gnu"),
    "intel": ("amd64", "x86_64-linux-gnu"),
    "amd64": ("amd64", "x86_64-linux-gnu"),
}

# dpkg startup needs diff and ldconfig in PATH; sed and grep keep maintainer
# scripts and shell usage sane.
SEED_PACKAGES = [
    "apt",
    "dpkg",
    "sqv",
    "bash",
    "dash",
    "coreutils",
    "tar",
    "gzip",
    "xz-utils",
    "diffutils",
    "libc-bin",
    "sed",
    "grep",
    # Runtime dependencies of the OpenSSH 10.6p2 payload shipped in the rootfs.
    "libssl3t64",
    "libcrypt1",
    "zlib1g",
    "libzstd1",
]

# We write our own /etc config; these packages own files we must not import.
SKIP_PACKAGES = {"base-files", "debian-archive-keyring"}

# Files that are documentation, translations, build-time helpers, or host
# state we never want in the flat rootfs.
EXCL_PREFIX = (
    "/usr/share/doc/",
    "/usr/share/man/",
    "/usr/share/locale/",
    "/usr/share/lintian/",
    "/usr/share/info/",
    "/usr/share/bash-completion/",
    "/usr/share/apport/",
    "/usr/share/doc-base/",
    "/usr/lib/systemd/",
    "/usr/libexec/",
    "/var/lib/",
    "/etc/cron",
    "/etc/logrotate",
    "/etc/rc",
    "/etc/init.d/",
    "/usr/share/zoneinfo/",
    "/usr/share/perl5/",
)
EXCL_EXACT = {
    "/usr/share/doc",
    "/usr/share/man",
    "/usr/share/locale",
    "/usr/share/lintian",
    "/usr/share/bash-completion",
    "/usr/share/info",
    "/usr/lib/systemd",
    "/usr/libexec",
    "/etc/cron.daily",
    "/etc/logrotate.d",
    "/usr/share/perl5",
    "/usr/lib/aarch64-linux-gnu/gconv",
    "/usr/lib/x86_64-linux-gnu/gconv",
}

SOURCES_TEMPLATE = """Types: deb
URIs: {repo_url}
Suites: stable
Components: main hobbyos
Architectures: {debarch}
Signed-By: /usr/share/keyrings/hobbyos-archive.gpg
"""

APT_CONF_TEXT = """Acquire::Languages "none";
APT::Install-Recommends "false";
APT::Install-Suggests "false";
Acquire::AllowInsecureRepositories "false";
Acquire::AllowDowngradeToInsecureRepositories "false";
APT::Get::AllowUnauthenticated "false";
APT::Sandbox::User "root";
"""

PREFERENCES_TEXT = """Package: *
Pin: release o=HobbyOS
Pin-Priority: 900
"""

PASSWD_TEXT = """root:x:0:0:root:/root:/bin/sh
hobby:x:1000:1000:HobbyOS user:/home/hobby:/bin/bash
sshd:x:105:105:sshd privilege separation:/run/sshd:/usr/sbin/nologin
_apt:x:65534:65534::/nonexistent:/usr/sbin/nologin
"""

GROUP_TEXT = """root:x:0:
hobby:x:1000:
sshd:x:105:
_apt:x:65534:
"""

# HobbyOS has no passwords: all entries are locked (*).  The SSH server is
# public-key only (see tools/openssh/conf/sshd_config).
SHADOW_TEXT = """root:*:19000:0:99999:7:::
hobby:*:19000:0:99999:7:::
sshd:*:19000:0:99999:7:::
_apt:*:19000:0:99999:7:::
"""

NSSWITCH_TEXT = """passwd: files
group: files
hosts: files dns
"""

DPKG_CFG_TEXT = """no-debsig
log /var/log/dpkg.log
"""


class MissingImageError(Exception):
    """No rootfs image could be located."""


def repo_root() -> Path:
    # tools/pkg/stage_apt_stack.py -> repo root
    return Path(__file__).resolve().parents[2]


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    p = argparse.ArgumentParser(
        description="Stage a minimal Debian 13 apt/dpkg runtime into a rootfs stage."
    )
    p.add_argument(
        "--root",
        help="target rootfs staging directory, e.g. obj/arm/rootfs_stage",
    )
    p.add_argument(
        "--arch",
        choices=sorted(ARCH_INFO),
        default="arm",
        help="HobbyOS architecture (default: arm)",
    )
    p.add_argument(
        "--rootfs-image",
        help="Debian 13 rootfs image (.ext2 or .ext2.zst)",
    )
    p.add_argument(
        "--repo-url",
        default=DEFAULT_REPO_URL,
        help=f"HobbyOS apt archive URL (default: {DEFAULT_REPO_URL})",
    )
    p.add_argument(
        "--keyring",
        default=None,
        help="archive public keyring (default: tools/pkg/keys/hobbyos-archive.gpg in repo)",
    )
    p.add_argument("--debugfs", default=None, help="path to e2fsprogs debugfs")
    p.add_argument("--quiet", action="store_true", help="suppress progress output")
    p.add_argument(
        "--list-packages",
        action="store_true",
        help="print selected package names and exit",
    )
    p.add_argument(
        "--if-available",
        action="store_true",
        help="exit 0 without touching --root when no rootfs image is available",
    )
    p.add_argument(
        "--check-image",
        action="store_true",
        help="exit 0 if a rootfs image is available for --arch, 1 otherwise",
    )
    args = p.parse_args(argv)
    if not args.list_packages and not args.check_image and not args.root:
        p.error("--root is required")
    return args


def default_image_paths(debarch: str) -> list[Path]:
    cands = [
        Path(f"/tmp/hobbyos-chrome-rootfs/debian13-{debarch}-rootfs.ext2.zst"),
        Path(f"/tmp/hobbyos-chrome-rootfs/debian13-{debarch}-rootfs.ext2"),
        Path(f"/tmp/d13-{debarch}.ext2"),
    ]
    if debarch == "arm64":
        cands.append(Path("/tmp/d13-arm64.ext2"))
    seen: set[Path] = set()
    out: list[Path] = []
    for c in cands:
        if c not in seen:
            seen.add(c)
            out.append(c)
    return out


def resolve_image_path(raw: Path) -> Path | None:
    if not raw.is_file():
        return None
    if raw.name.endswith(".zst"):
        sibling = raw.with_suffix("")
        if sibling.is_file():
            return sibling
    return raw


def find_image(args: argparse.Namespace, debarch: str) -> Path:
    if args.rootfs_image:
        raw = Path(args.rootfs_image).expanduser()
        resolved = resolve_image_path(raw)
        if resolved is None:
            raise MissingImageError(f"rootfs image not found: {raw}")
        return resolved
    cands = default_image_paths(debarch)
    for cand in cands:
        resolved = resolve_image_path(cand)
        if resolved is not None:
            return resolved
    joined = ", ".join(str(c) for c in cands)
    raise MissingImageError(
        f"no Debian 13 {debarch} rootfs image found (looked in: {joined})"
    )


def find_zstd() -> str | None:
    for cand in (
        shutil.which("zstd"),
        "/opt/homebrew/bin/zstd",
        "/usr/local/bin/zstd",
        "/usr/bin/zstd",
    ):
        if cand and os.path.isfile(cand) and os.access(cand, os.X_OK):
            return cand
    return None


def materialize_image(image: Path, quiet: bool) -> tuple[Path, Path | None]:
    """Return (ext2_path, temp_path_to_clean). Decompresses .zst if needed."""
    if not image.name.endswith(".zst"):
        return image, None
    sibling = image.with_suffix("")
    if sibling.is_file():
        return sibling, None
    zstd = find_zstd()
    if zstd is None:
        raise RuntimeError(
            f"zstd not found; cannot decompress {image} (install zstd or provide .ext2)"
        )
    if not quiet:
        print(f"stage_apt_stack: decompressing {image} ...", file=sys.stderr)
    fd, tmp_name = tempfile.mkstemp(prefix="hobbyos-d13-rootfs-", suffix=".ext2")
    os.close(fd)
    tmp = Path(tmp_name)
    try:
        r = subprocess.run(
            [zstd, "-d", "-q", "-f", "-o", str(tmp), str(image)],
            capture_output=True,
            text=True,
        )
        if r.returncode != 0:
            raise RuntimeError(
                f"zstd failed to decompress {image}: {r.stderr.strip()[:200]}"
            )
        return tmp, tmp
    except Exception:
        try:
            tmp.unlink()
        except OSError:
            pass
        raise


def find_debugfs(explicit: str | None) -> str:
    if explicit:
        p = Path(explicit).expanduser()
        if p.is_file() and os.access(p, os.X_OK):
            return str(p)
        raise RuntimeError(f"debugfs not found or not executable: {p}")
    cands: list[str] = []
    which = shutil.which("debugfs")
    if which:
        cands.append(which)
    cands.extend(
        [
            "/opt/homebrew/opt/e2fsprogs/sbin/debugfs",
            "/opt/homebrew/sbin/debugfs",
            "/opt/homebrew/bin/debugfs",
            "/usr/local/sbin/debugfs",
            "/usr/sbin/debugfs",
            "/sbin/debugfs",
            "/usr/bin/debugfs",
        ]
    )
    for cand in cands:
        if os.path.isfile(cand) and os.access(cand, os.X_OK):
            return cand
    raise RuntimeError("debugfs not found (install e2fsprogs or pass --debugfs)")


def dbg_quote(path: str) -> str:
    if any(ch.isspace() for ch in path) or '"' in path:
        if '"' in path:
            raise ValueError(f"cannot quote debugfs path containing quote: {path!r}")
        return f'"{path}"'
    return path


class DebugFS:
    def __init__(self, binary: str, image: Path):
        self.binary = binary
        self.image = str(image)

    def _run(
        self,
        args: list[str],
        *,
        text: bool = True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    ) -> subprocess.CompletedProcess:
        return subprocess.run(
            [self.binary, *args, self.image],
            stdout=stdout,
            stderr=stderr,
            text=text,
            errors="replace" if text else None,
        )

    def cat(self, path: str) -> bytes | None:
        r = self._run(["-R", f"cat {dbg_quote(path)}"], text=False)
        if not r.stdout:
            return None
        return r.stdout

    def _run_script(
        self,
        commands: list[str],
        *,
        text: bool = True,
        stdout=subprocess.PIPE,
    ) -> subprocess.CompletedProcess:
        fd, cmd_path = tempfile.mkstemp(prefix="hobbyos-debugfs-", suffix=".cmd")
        try:
            with os.fdopen(fd, "w", encoding="utf-8") as f:
                for c in commands:
                    f.write(c + "\n")
            return self._run(
                ["-f", cmd_path],
                text=text,
                stdout=stdout,
                stderr=subprocess.PIPE,
            )
        finally:
            try:
                os.unlink(cmd_path)
            except OSError:
                pass

    @staticmethod
    def _parse_stat(lines: list[str]) -> tuple[str, int, str | None, int] | None:
        txt = "\n".join(lines)
        m_type = re.search(r"Type:\s*(\w+)", txt)
        if not m_type:
            return None
        m_mode = re.search(r"Mode:\s*([0-7]+)", txt)
        mode = int(m_mode.group(1), 8) if m_mode else 0o644
        m_size = re.search(r"\bSize:\s*(\d+)", txt)
        size = int(m_size.group(1)) if m_size else 0
        m_fast = re.search(r'Fast link dest: "(.*)"', txt)
        fast = m_fast.group(1) if m_fast else None
        return m_type.group(1), mode, fast, size

    def _stat_single(self, path: str):
        r = self._run(["-R", f"stat {dbg_quote(path)}"])
        lines = r.stdout.splitlines()
        # Drop the echoed "debugfs: stat ..." line if present.
        if lines and lines[0].startswith("debugfs: stat "):
            lines = lines[1:]
        return self._parse_stat(lines)

    def stat_many(self, paths: list[str]) -> dict[str, tuple[str, int, str | None, int] | None]:
        """Batch `stat` over paths; falls back to per-file on parse mismatch."""
        results: dict[str, tuple[str, int, str | None, int] | None] = {}
        chunk_size = 400
        for i in range(0, len(paths), chunk_size):
            chunk = paths[i : i + chunk_size]
            commands = [f"stat {dbg_quote(p)}" for p in chunk]
            r = self._run_script(commands, text=True)
            blocks: list[list[str]] = []
            cur: list[str] | None = None
            for line in r.stdout.splitlines():
                if line.startswith("debugfs: stat "):
                    if cur is not None:
                        blocks.append(cur)
                    cur = []
                elif cur is not None:
                    cur.append(line)
            if cur is not None:
                blocks.append(cur)
            if len(blocks) != len(chunk):
                for p in chunk:
                    results[p] = self._stat_single(p)
                continue
            for path, lines in zip(chunk, blocks):
                results[path] = self._parse_stat(lines)
        return results

    def dump_many(self, items: list[tuple[str, str]]) -> list[tuple[str, str]]:
        """Batch `dump` src->dst; returns items whose destination is missing."""
        failures: list[tuple[str, str]] = []
        chunk_size = 200
        for i in range(0, len(items), chunk_size):
            chunk = items[i : i + chunk_size]
            commands = [
                f"dump {dbg_quote(src)} {dbg_quote(dst)}" for src, dst in chunk
            ]
            self._run_script(commands, text=False, stdout=subprocess.DEVNULL)
            for src, dst in chunk:
                if not os.path.isfile(dst) or os.path.islink(dst):
                    failures.append((src, dst))
        return failures


def parse_status(text: str) -> dict[str, dict[str, str]]:
    pkgs: dict[str, dict[str, str]] = {}
    stanzas = [s.strip() for s in text.split("\n\n") if s.strip()]
    for stanza in stanzas:
        d: dict[str, str] = {}
        last: str | None = None
        for line in stanza.splitlines():
            if line[:1] in " \t" and last:
                d[last] += "\n" + line
            elif ":" in line:
                k, v = line.split(":", 1)
                last = k
                d[k] = v.strip()
        if "Package" in d:
            pkgs.setdefault(d["Package"], d)
    return pkgs


def deps_of(pkgs: dict[str, dict[str, str]], name: str, field: str) -> list[str]:
    value = pkgs.get(name, {}).get(field)
    if not value:
        return []
    dep_groups: list[str] = []
    depth = 0
    cur = ""
    for ch in value:
        if ch == "(":
            depth += 1
        elif ch == ")":
            depth = max(0, depth - 1)
        if ch == "," and depth == 0:
            if cur.strip():
                dep_groups.append(cur.strip())
            cur = ""
        else:
            cur += ch
    if cur.strip():
        dep_groups.append(cur.strip())

    names: list[str] = []
    for group in dep_groups:
        for opt in group.split("|"):
            m = re.match(r"([A-Za-z0-9.+_-]+)", opt.strip())
            if m:
                names.append(m.group(1))
                break  # first alternative only
    return names


def resolve_closure(pkgs: dict[str, dict[str, str]], seeds: list[str]) -> set[str]:
    seen: set[str] = set()
    stack = list(seeds)
    while stack:
        name = stack.pop()
        if name in seen or name not in pkgs:
            continue
        seen.add(name)
        for field in ("Pre-Depends", "Depends"):
            for dep in deps_of(pkgs, name, field):
                if dep not in seen:
                    stack.append(dep)
    return seen


def get_file_list(
    dbg: DebugFS, pkg: str, debarch: str, warned: set[str]
) -> list[str]:
    for cand in (f"{pkg}.list", f"{pkg}:{debarch}.list"):
        data = dbg.cat(f"/var/lib/dpkg/info/{cand}")
        if data:
            return [
                line.strip()
                for line in data.decode("utf-8", "replace").splitlines()
                if line.strip()
            ]
    if pkg not in warned:
        warned.add(pkg)
        print(
            f"stage_apt_stack: warning: no dpkg file list for package {pkg}",
            file=sys.stderr,
        )
    return []


def is_excluded(path: str, ld_conf_path: str) -> bool:
    if path in EXCL_EXACT:
        return True
    if any(path.startswith(prefix) for prefix in EXCL_PREFIX):
        return True
    if path.startswith("/etc/"):
        # We write all config ourselves; only keep the multiarch ld config.
        if path != ld_conf_path:
            return True
    return False


def safe_unlink(path: Path) -> bool:
    """Remove a file or symlink (not a directory). Returns True if gone."""
    try:
        if os.path.islink(path) or os.path.isfile(path):
            os.unlink(path)
            return True
        if not os.path.lexists(path):
            return True
    except OSError:
        pass
    return False


def write_text_file(path: Path, text: str, mode: int = 0o644) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    if os.path.islink(path):
        os.unlink(path)
    path.write_text(text, encoding="utf-8")
    try:
        os.chmod(path, mode)
    except OSError:
        pass


def write_shell_defaults(root: Path) -> None:
    """Install the HobbyOS default PATH for sh/bash login + interactive bash."""
    write_text_file(root / "etc/profile.d/hobbyos-path.sh", PROFILE_D_TEXT)
    write_text_file(root / "etc/profile", PROFILE_TEXT)
    write_text_file(root / "etc/bash.bashrc", BASH_BASHRC_TEXT)


def stage_stack(
    args: argparse.Namespace,
    image_path: Path,
    dbg_bin: str,
    keyring: Path,
    debarch: str,
    triple: str,
) -> int:
    root = Path(args.root).expanduser()
    quiet = args.quiet
    dbg = DebugFS(dbg_bin, image_path)

    status_data = dbg.cat("/var/lib/dpkg/status")
    if not status_data:
        print(
            f"stage_apt_stack: error: could not read /var/lib/dpkg/status from {image_path}",
            file=sys.stderr,
        )
        return 1
    pkgs = parse_status(status_data.decode("utf-8", "replace"))
    closure = resolve_closure(pkgs, SEED_PACKAGES)
    selected = sorted(closure - SKIP_PACKAGES)

    if args.list_packages:
        for name in selected:
            print(name)
        return 0

    root.mkdir(parents=True, exist_ok=True)

    # ---- collect file lists ------------------------------------------------
    ld_conf_rel = f"/etc/ld.so.conf.d/{triple}.conf"
    paths: list[str] = []
    seen_paths: set[str] = set()
    warned_pkgs: set[str] = set()
    for pkg in selected:
        for p in get_file_list(dbg, pkg, debarch, warned_pkgs):
            if p in seen_paths or p == "/" or p == "/." or not p.startswith("/"):
                continue
            if is_excluded(p, ld_conf_rel):
                continue
            seen_paths.add(p)
            paths.append(p)

    if not quiet:
        print(
            f"stage_apt_stack: extracted file list: {len(paths)} paths from {len(selected)} packages",
            file=sys.stderr,
        )

    # ---- stat everything in batches ---------------------------------------
    stats = dbg.stat_many(paths)

    dirs: list[tuple[str, Path]] = []
    links: list[tuple[str, Path, int, str | None]] = []
    regulars: list[tuple[str, Path, int, int]] = []
    missing = 0

    for p in paths:
        dst = root / p.lstrip("/")
        info = stats.get(p)
        if info is None:
            missing += 1
            if not quiet:
                print(f"stage_apt_stack: warning: missing in image: {p}", file=sys.stderr)
            continue
        typ, mode, fast, size = info
        if typ == "directory":
            dirs.append((p, dst))
        elif typ == "symlink":
            links.append((p, dst, mode, fast))
        elif typ == "regular":
            regulars.append((p, dst, mode, size))
        else:
            missing += 1
            if not quiet:
                print(
                    f"stage_apt_stack: warning: unsupported type {typ} for {p}",
                    file=sys.stderr,
                )

    # ---- directories -------------------------------------------------------
    for p, dst in dirs:
        try:
            dst.mkdir(parents=True, exist_ok=True)
        except OSError as e:
            if not quiet:
                print(f"stage_apt_stack: warning: mkdir {dst}: {e}", file=sys.stderr)

    # ---- regular files -----------------------------------------------------
    # Prepare destinations/parents before the single batched dump pass.
    dump_items: list[tuple[str, str, int, int]] = []
    for p, dst, mode, size in regulars:
        try:
            dst.parent.mkdir(parents=True, exist_ok=True)
        except OSError as e:
            missing += 1
            if not quiet:
                print(f"stage_apt_stack: warning: mkdir {dst.parent}: {e}", file=sys.stderr)
            continue
        if os.path.isdir(dst) and not os.path.islink(dst):
            missing += 1
            if not quiet:
                print(
                    f"stage_apt_stack: warning: destination is a directory: {dst}",
                    file=sys.stderr,
                )
            continue
        if os.path.lexists(dst):
            if not safe_unlink(dst):
                missing += 1
                if not quiet:
                    print(
                        f"stage_apt_stack: warning: cannot replace {dst}",
                        file=sys.stderr,
                    )
                continue
        dump_items.append((p, str(dst), mode, size))

    failures = dbg.dump_many([(src, dst) for src, dst, _, _ in dump_items])
    failed_srcs = {src for src, _ in failures}
    files_written = 0
    bytes_written = 0
    for src, dst, mode, size in dump_items:
        if src in failed_srcs:
            missing += 1
            if not quiet:
                print(
                    f"stage_apt_stack: warning: dump failed for {src}", file=sys.stderr
                )
            continue
        try:
            os.chmod(dst, mode & 0o7777)
        except OSError:
            pass
        try:
            bytes_written += os.path.getsize(dst)
        except OSError:
            bytes_written += size
        files_written += 1

    # ---- symlinks ----------------------------------------------------------
    symlinks_written = 0
    for p, dst, mode, fast in links:
        target = fast
        if target is None:
            data = dbg.cat(p)
            if data is not None:
                target = data.decode("utf-8", "replace")
        if target is None or target == "":
            missing += 1
            if not quiet:
                print(
                    f"stage_apt_stack: warning: no symlink target for {p}", file=sys.stderr
                )
            continue
        try:
            dst.parent.mkdir(parents=True, exist_ok=True)
            if os.path.isdir(dst) and not os.path.islink(dst):
                missing += 1
                if not quiet:
                    print(
                        f"stage_apt_stack: warning: destination is a directory: {dst}",
                        file=sys.stderr,
                    )
                continue
            if os.path.lexists(dst):
                os.unlink(dst)
            os.symlink(target, dst)
            symlinks_written += 1
        except OSError as e:
            missing += 1
            if not quiet:
                print(
                    f"stage_apt_stack: warning: symlink {dst}: {e}", file=sys.stderr
                )

    # ---- base layout -------------------------------------------------------
    for rel in (
        "bin",
        "dev",
        "proc",
        "sys",
        "tmp",
        "etc/apt/sources.list.d",
        "etc/apt/apt.conf.d",
        "etc/apt/preferences.d",
        "etc/dpkg",
        "etc/profile.d",
        "usr/share/keyrings",
        "var/lib/dpkg/updates",
        "var/lib/dpkg/info",
        "var/lib/dpkg/triggers",
        "var/lib/apt/lists/partial",
        "var/cache/apt/archives/partial",
        "var/log",
    ):
        (root / rel).mkdir(parents=True, exist_ok=True)
    try:
        os.chmod(root / "tmp", 0o1777)
    except OSError:
        pass

    # root-level lib -> usr/lib when lib is absent (merged-usr layout)
    lib_link = root / "lib"
    if not os.path.lexists(lib_link):
        try:
            os.symlink("usr/lib", lib_link)
        except OSError as e:
            if not quiet:
                print(
                    f"stage_apt_stack: warning: cannot create lib symlink: {e}",
                    file=sys.stderr,
                )

    # bin/sh -> ../usr/bin/dash; never disturb an existing bin/sh
    bin_sh = root / "bin" / "sh"
    if not os.path.lexists(bin_sh):
        try:
            os.symlink("../usr/bin/dash", bin_sh)
        except OSError as e:
            if not quiet:
                print(
                    f"stage_apt_stack: warning: cannot create bin/sh symlink: {e}",
                    file=sys.stderr,
                )

    # bin/bash -> ../usr/bin/bash: the staged Debian bash lives at usr/bin/bash
    # (merged-/usr package path) while PASSWD_TEXT gives hobby /bin/bash and
    # sshd's XSESSION launcher invokes /bin/bash; never disturb an existing one.
    bin_bash = root / "bin/bash"
    if (root / "usr/bin/bash").exists() and not os.path.lexists(bin_bash):
        try:
            os.makedirs(bin_bash.parent, exist_ok=True)
            os.symlink("../usr/bin/bash", bin_bash)
        except OSError as e:
            if not quiet:
                print(
                    f"stage_apt_stack: warning: cannot create bin/bash symlink: {e}",
                    file=sys.stderr,
                )

    # ---- config files ------------------------------------------------------
    repo_url = args.repo_url.rstrip("/") or args.repo_url
    write_text_file(
        root / "etc/apt/sources.list.d/hobbyos.sources",
        SOURCES_TEMPLATE.format(repo_url=repo_url, debarch=debarch),
    )
    write_text_file(root / "etc/apt/apt.conf.d/99hobbyos", APT_CONF_TEXT)
    write_text_file(root / "etc/apt/preferences.d/10hobbyos", PREFERENCES_TEXT)

    keyring_dst = root / "usr/share/keyrings/hobbyos-archive.gpg"
    keyring_dst.parent.mkdir(parents=True, exist_ok=True)
    if os.path.islink(keyring_dst):
        os.unlink(keyring_dst)
    shutil.copyfile(keyring, keyring_dst)
    try:
        os.chmod(keyring_dst, 0o644)
    except OSError:
        pass

    write_text_file(root / "etc/passwd", PASSWD_TEXT)
    write_text_file(root / "etc/group", GROUP_TEXT)
    write_text_file(root / "etc/shadow", SHADOW_TEXT, 0o640)
    write_text_file(root / "etc/nsswitch.conf", NSSWITCH_TEXT)
    write_shell_defaults(root)

    ld_conf_dst = root / ld_conf_rel.lstrip("/")
    if not ld_conf_dst.is_file():
        write_text_file(ld_conf_dst, f"/usr/lib/{triple}\n")

    write_text_file(root / "etc/dpkg/dpkg.cfg", DPKG_CFG_TEXT)
    write_text_file(root / "var/lib/dpkg/arch", f"{debarch}\n")

    status_path = root / "var/lib/dpkg/status"
    if not os.path.lexists(status_path):
        status_path.touch()
        try:
            os.chmod(status_path, 0o644)
        except OSError:
            pass

    resolv = root / "etc/resolv.conf"
    if not os.path.lexists(resolv):
        write_text_file(resolv, "nameserver 10.0.2.3\n")

    if not quiet:
        mib = bytes_written / (1024.0 * 1024.0)
        print(
            f"stage_apt_stack: staged {len(selected)} packages into {root}",
            file=sys.stderr,
        )
        print(
            f"  files={files_written} symlinks={symlinks_written} "
            f"bytes={bytes_written} ({mib:.1f} MiB) missing={missing}",
            file=sys.stderr,
        )
    return 0


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    debarch, triple = ARCH_INFO[args.arch]

    if args.check_image:
        try:
            found = find_image(args, debarch)
            if found.name.endswith(".zst") and find_zstd() is None:
                if not args.quiet:
                    print(
                        f"stage_apt_stack: zstd not available to decompress {found}",
                        file=sys.stderr,
                    )
                return 1
            return 0
        except MissingImageError as e:
            if not args.quiet:
                print(f"stage_apt_stack: {e}", file=sys.stderr)
            return 1
        except Exception as e:  # noqa: BLE001
            if not args.quiet:
                print(f"stage_apt_stack: {e}", file=sys.stderr)
            return 1

    temp_image: Path | None = None
    try:
        try:
            image = find_image(args, debarch)
        except MissingImageError as e:
            if args.if_available:
                print(
                    f"stage_apt_stack: warning: {e}; skipping apt stack staging",
                    file=sys.stderr,
                )
                return 0
            print(f"stage_apt_stack: error: {e}", file=sys.stderr)
            return 2

        if args.list_packages:
            try:
                dbg_bin = find_debugfs(args.debugfs)
                image_path, temp_image = materialize_image(image, args.quiet)
                dbg = DebugFS(dbg_bin, image_path)
                data = dbg.cat("/var/lib/dpkg/status")
                if not data:
                    raise RuntimeError(
                        f"could not read /var/lib/dpkg/status from {image_path}"
                    )
                pkgs = parse_status(data.decode("utf-8", "replace"))
            except Exception as e:  # noqa: BLE001
                print(f"stage_apt_stack: error: {e}", file=sys.stderr)
                return 1
            selected = sorted(
                resolve_closure(pkgs, SEED_PACKAGES) - SKIP_PACKAGES
            )
            for name in selected:
                print(name)
            return 0

        if args.keyring:
            keyring = Path(args.keyring).expanduser()
        else:
            keyring = repo_root() / "tools/pkg/keys/hobbyos-archive.gpg"
        if not keyring.is_file():
            print(
                f"stage_apt_stack: error: keyring not found: {keyring}",
                file=sys.stderr,
            )
            return 1

        try:
            dbg_bin = find_debugfs(args.debugfs)
        except Exception as e:  # noqa: BLE001
            print(f"stage_apt_stack: error: {e}", file=sys.stderr)
            return 1

        try:
            image_path, temp_image = materialize_image(image, args.quiet)
        except Exception as e:  # noqa: BLE001
            print(f"stage_apt_stack: error: {e}", file=sys.stderr)
            return 1

        return stage_stack(
            args, image_path, dbg_bin, keyring, debarch, triple
        )
    finally:
        if temp_image is not None:
            try:
                temp_image.unlink()
            except OSError:
                pass


if __name__ == "__main__":
    sys.exit(main())
