#!/usr/bin/env python3
"""Inject a file tree into an ext2/ext3/ext4 image with `debugfs -w`.

Why this exists: the package gates must put the HobbyOS archive keyring, the
DEB822 source and the policy files into a *pre-built* Debian 13 rootfs image,
on a macOS host where the image cannot be loop-mounted and (for arm64) cannot
even be chrooted.  `debugfs` is the only tool both hosts share, and it preserves
Debian ownership, modes and symlinks — which a naive tar-over-FAT staging step
does not.

Contract:

* `--stage-dir` is a local directory; every regular file under it is written to
  the same absolute path inside the image (stage `etc/apt/...` -> `/etc/apt/...`).
* Missing parent directories are created.  An existing file is replaced.
* Modes come from the staged file (`sif ... mode`), ownership is left as-is
  (root on a Debian rootfs image).
* The script **refuses** to write through a symlinked parent directory (e.g.
  `/lib -> usr/lib`) instead of silently landing in the wrong place — the same
  class of bug that made the Chrome lane stage `/LIB64` while ld.so looked in
  `/lib64`.
* `--verify` re-reads each path with `debugfs cat/stat` and fails if a byte
  differs, so a gate never trusts the injector's own exit code.

Exit codes: 0 ok, 1 verification failed, 2 usage/refusal.
"""

from __future__ import annotations

import argparse
import hashlib
import os
import shutil
import subprocess
import sys
from pathlib import Path

DEBUGFS_CANDIDATES = [
    "/opt/homebrew/opt/e2fsprogs/sbin/debugfs",
    "/usr/local/opt/e2fsprogs/sbin/debugfs",
    "/sbin/debugfs",
    "/usr/sbin/debugfs",
    "/usr/bin/debugfs",
]


def find_debugfs(explicit: str | None) -> str:
    if explicit:
        return explicit
    for c in DEBUGFS_CANDIDATES:
        if os.path.isfile(c) and os.access(c, os.X_OK):
            return c
    found = shutil.which("debugfs")
    if found:
        return found
    raise SystemExit("inject_rootfs: debugfs not found (install e2fsprogs)")


def q(path: str) -> str:
    """Quote a path for debugfs' command language."""
    return '"' + path.replace("\\", "\\\\").replace('"', '\\"') + '"'


def debugfs_run(debugfs: str, image: str, cmd: str, write: bool = False) -> tuple[int, str]:
    args = [debugfs] + (["-w"] if write else []) + ["-R", cmd, image]
    r = subprocess.run(args, capture_output=True, text=True)
    return r.returncode, (r.stdout or "") + (r.stderr or "")


def debugfs_cat(debugfs: str, image: str, path: str) -> bytes | None:
    """File content from the image, as BYTES.  stdout only (debugfs prints its
    version banner on stderr), and no text decoding: the keyring is binary."""
    r = subprocess.run([debugfs, "-R", f"cat {q(path)}", image],
                       capture_output=True)
    if r.returncode != 0 or not r.stdout:
        return None
    return r.stdout


def stat_kind(debugfs: str, image: str, path: str) -> str | None:
    rc, out = debugfs_run(debugfs, image, f"stat {q(path)}")
    if rc != 0 or "Inode:" not in out:
        return None
    if "Type: symlink" in out:
        return "symlink"
    if "Type: directory" in out:
        return "dir"
    return "file"


def parent_dirs(rel: str) -> list[str]:
    parts = rel.strip("/").split("/")[:-1]
    out, cur = [], ""
    for p in parts:
        cur += "/" + p
        out.append(cur)
    return out


def inject(debugfs: str, image: str, stage: Path, verbose: bool) -> list[str]:
    files = sorted(p for p in stage.rglob("*") if p.is_file())
    if not files:
        raise SystemExit(f"inject_rootfs: {stage} has no regular files")
    cmds: list[str] = []
    written: list[str] = []
    checked_dirs: set[str] = set()
    for f in files:
        rel = "/" + str(f.relative_to(stage))
        for d in parent_dirs(rel):
            if d in checked_dirs:
                continue
            checked_dirs.add(d)
            kind = stat_kind(debugfs, image, d)
            if kind == "symlink":
                raise SystemExit(
                    f"inject_rootfs: refusing to write through symlinked directory {d} "
                    f"(resolve the real path first)")
            if kind is None:
                cmds.append(f"mkdir {q(d)}")
            elif kind == "file":
                raise SystemExit(f"inject_rootfs: {d} exists as a file, not a directory")
        mode = f.stat().st_mode & 0o7777
        if stat_kind(debugfs, image, rel) is not None:
            cmds.append(f"rm {q(rel)}")
        cmds.append(f"write {q(str(f))} {q(rel)}")
        cmds.append(f"sif {q(rel)} mode 0{mode:o}")
        written.append(rel)

    with subprocess_run_cmdfile(debugfs, image, cmds) as log:
        if verbose:
            print(log.strip()[-2000:])
    return written


class subprocess_run_cmdfile:
    """Context manager: run one debugfs batch from a temp command file."""

    def __init__(self, debugfs: str, image: str, cmds: list[str]) -> None:
        self.debugfs, self.image, self.cmds = debugfs, image, cmds
        self.tmp = None

    def __enter__(self) -> str:
        import tempfile
        fd, self.tmp = tempfile.mkstemp(prefix="inject-cmds-", suffix=".txt")
        with os.fdopen(fd, "w") as fh:
            fh.write("\n".join(self.cmds) + "\n")
        r = subprocess.run([self.debugfs, "-w", "-f", self.tmp, self.image],
                           capture_output=True, text=True)
        out = (r.stdout or "") + (r.stderr or "")
        # debugfs exits 0 even when individual commands note "already exists";
        # a real failure prints "File not found" / "No space".
        bad = [ln for ln in out.splitlines()
               if "File not found" in ln or "No space" in ln or "Permission denied" in ln]
        if bad:
            raise SystemExit("inject_rootfs: debugfs reported: " + "; ".join(bad[:5]))
        return out

    def __exit__(self, *exc) -> None:
        if self.tmp and os.path.exists(self.tmp):
            os.unlink(self.tmp)


def verify(debugfs: str, image: str, stage: Path, paths: list[str]) -> list[str]:
    bad: list[str] = []
    for rel in paths:
        local = stage / rel.lstrip("/")
        want = hashlib.sha256(local.read_bytes()).hexdigest()
        out = debugfs_cat(debugfs, image, rel)
        if out is None:
            bad.append(f"{rel}: unreadable")
            continue
        got = hashlib.sha256(out).hexdigest()
        if got != want:
            bad.append(f"{rel}: content differs ({len(out)} bytes read)")
    return bad


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--image", required=True, help="ext2/3/4 image to modify in place")
    ap.add_argument("--stage-dir", required=True,
                    help="local tree; etc/apt/x -> /etc/apt/x in the image")
    ap.add_argument("--debugfs")
    ap.add_argument("--verify", action="store_true",
                    help="re-read every written path and compare content")
    ap.add_argument("--list-only", action="store_true")
    ap.add_argument("--verbose", action="store_true")
    args = ap.parse_args()

    if not os.path.isfile(args.image):
        print(f"inject_rootfs: no such image: {args.image}", file=sys.stderr)
        return 2
    debugfs = find_debugfs(args.debugfs)
    stage = Path(args.stage_dir)
    if not stage.is_dir():
        print(f"inject_rootfs: no such stage dir: {stage}", file=sys.stderr)
        return 2
    if args.list_only:
        for p in sorted(stage.rglob("*")):
            if p.is_file():
                print("/" + str(p.relative_to(stage)))
        return 0

    written = inject(debugfs, args.image, stage, args.verbose)
    print(f"inject_rootfs: wrote {len(written)} files into {args.image}")
    for w in written:
        print("  " + w)
    if args.verify:
        bad = verify(debugfs, args.image, stage, written)
        if bad:
            print("inject_rootfs: VERIFY FAILED", file=sys.stderr)
            for b in bad:
                print("  " + b, file=sys.stderr)
            return 1
        print(f"inject_rootfs: verify ok ({len(written)} files byte-identical)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
