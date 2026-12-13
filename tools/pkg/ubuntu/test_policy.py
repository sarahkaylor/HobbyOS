#!/usr/bin/env python3
"""Host tests for the Ubuntu dependency policy (no guest, no network).

Run: python3 tools/pkg/ubuntu/test_policy.py
Prints `PASS n/n` and exits 0 only when every case behaves.

Each case is written as a *falsifiable* pair: the allow path and the deny path
through the same code, because a gate that has never been seen to refuse
anything is not evidence.
"""

from __future__ import annotations

import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
GUARD = HERE / "guard_check.py"
GEN = HERE / "gen_sources.py"

checks = 0
fails = 0


def check(cond: bool, msg: str, detail: str = "") -> None:
    global checks, fails
    checks += 1
    if cond:
        print(f"  PASS: {msg}")
    else:
        fails += 1
        print(f"  FAIL: {msg}" + (f"\n        {detail}" if detail else ""))


def run_guard(policy_dir: Path, lines: list[str]) -> subprocess.CompletedProcess:
    return subprocess.run(
        [sys.executable, str(GUARD), "--policy-dir", str(policy_dir)],
        input="\n".join(lines) + ("\n" if lines else ""),
        capture_output=True, text=True)


def main() -> int:
    tmp = Path(tempfile.mkdtemp(prefix="hobbyos-policy-"))
    try:
        policy = tmp / "policy"
        policy.mkdir()
        (policy / "hobbyos-allow.txt").write_text(
            "hobbyos-base\nhobbyos-games\ndoom\nfreedoom-wad\n")
        (policy / "ubuntu-allow.txt").write_text("zlib1g\nlibstdc++6\njq\n")
        (policy / "local-allow.txt").write_text("# empty on a fresh guest\n")

        print("=== guard_check: allow paths ===")
        r = run_guard(policy, ["hobbyos-games 1.0.0-1 arm64 0.9-1 all 2 /p.deb"])
        check(r.returncode == 0, "HobbyOS archive package is allowed", r.stderr)
        r = run_guard(policy, ["zlib1g 1:1.3 arm64 U U 2 /p.deb"])
        check(r.returncode == 0, "allowlisted Ubuntu library is allowed", r.stderr)
        r = run_guard(policy, [
            "libstdc++6 14.2 amd64 U U 2 /a.deb",
            "hobbyos-base 1.0.0-1 all U U 2 /b.deb"])
        check(r.returncode == 0, "multi-package transaction with both sources is allowed",
              r.stderr)
        r = run_guard(policy, [])
        check(r.returncode == 0, "empty transaction is a no-op (exit 0)", r.stderr)

        print("=== guard_check: deny paths (each must abort) ===")
        for name, why in [
            ("linux-image-6.1.0-13-amd64", "kernel image"),
            ("systemd", "init"),
            ("dbus", "message bus"),
            ("gdm3", "display manager"),
            ("xserver-xorg-core", "X server"),
            ("grub-efi-amd64", "bootloader"),
            ("util-linux", "core OS tooling"),
        ]:
            r = run_guard(policy, [f"{name} 1.0 amd64 U U 2 /x.deb"])
            check(r.returncode == 1, f"blocked: {why} ({name}) aborts",
                  f"rc={r.returncode} err={r.stderr.strip()[:200]}")
            check("blocked by policy rule" in r.stderr,
                  f"  ... and names the rule for {name}")

        r = run_guard(policy, ["libgtk-3-0 3.24 amd64 U U 2 /x.deb"])
        check(r.returncode == 1, "unknown package (not in either allowlist) aborts",
              f"rc={r.returncode}")
        check("not in the HobbyOS or Ubuntu allowlist" in r.stderr,
              "  ... with the 'add it deliberately' message")

        r = run_guard(policy, [
            "zlib1g 1:1.3 arm64 U U 2 /a.deb",
            "systemd 255 amd64 U U 2 /b.deb"])
        check(r.returncode == 1,
              "one blocked package aborts the whole transaction", f"rc={r.returncode}")

        print("=== guard_check: fail-closed on missing policy ===")
        empty = tmp / "empty"
        empty.mkdir()
        r = run_guard(empty, ["zlib1g 1:1.3 arm64 U U 2 /a.deb"])
        check(r.returncode == 2, "no allowlist files -> exit 2 (refuses to gate on nothing)",
              f"rc={r.returncode}")

        print("=== gen_sources: generated policy ===")
        out = tmp / "out"
        r = subprocess.run(
            [sys.executable, str(GEN), "--out-dir", str(out),
             "--hobbyos-origin", "repo.c.sarahkaylor.com"],
            capture_output=True, text=True)
        check(r.returncode == 0, "gen_sources succeeds on the shipped allowlist", r.stderr)
        for f in ("ubuntu-libs.sources", "50hobbyos-ubuntu-pin",
                  "hobbyos-allow.txt", "pkg-policy.conf"):
            check((out / f).exists(), f"wrote {f}")
        src = (out / "ubuntu-libs.sources").read_text()
        check("Signed-By: /usr/share/keyrings/ubuntu-archive-keyring.gpg" in src,
              "sources are bound to the Ubuntu keyring, not the HobbyOS key")
        pin = (out / "50hobbyos-ubuntu-pin").read_text()
        check("Pin-Priority: 900" in pin and "Pin-Priority: 100" in pin,
              "pin file gives HobbyOS priority over Ubuntu")

        print("=== gen_sources: contradictions are refused ===")
        bad_allow = tmp / "bad-allow.txt"
        bad_allow.write_text("zlib1g\ngdm3\n")
        r = subprocess.run(
            [sys.executable, str(GEN), "--out-dir", str(tmp / "out2"),
             "--allowlist", str(bad_allow)],
            capture_output=True, text=True)
        check(r.returncode == 2, "an allowlisted-but-blocked package fails generation",
              f"rc={r.returncode}")
        check(not (tmp / "out2").exists() or not any((tmp / "out2").iterdir()),
              "  ... and writes nothing")

        print(f"\nPASS {checks - fails}/{checks}")
        return 0 if fails == 0 else 1
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
