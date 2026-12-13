#!/usr/bin/env python3
"""HobbyOS install gate: the apt DPkg::Pre-Install-Pkgs hook.

apt invokes this once per transaction with one line per package on stdin
(protocol v3: `pkg version arch old-version old-arch action file`).  The hook
exits non-zero to abort the transaction *before* dpkg unpacks anything.

Two rules, both hard:

  1. **Blocklist.**  Any package whose name fullmatches a rule in
     `blocklist.txt` aborts the install.  Those are the Linux-core, service,
     boot, display-manager and storage packages HobbyOS must never take from an
     upstream archive.
  2. **Allowlist closure.**  Any package that is neither in the HobbyOS
     archive's own package list (`hobbyos-allow.txt`) nor in the Ubuntu
     allowlist (`ubuntu-allow.txt`) aborts.  Extending the policy is therefore a
     deliberate, reviewable act: add the name to a policy file (or the
     `local-allow.txt` override on the guest) — not a side effect of a
     dependency.

The point is that pinning alone cannot express this: APT pin priorities are a
preference, and a transitive dependency pulled in by an allowed package is
exactly the case a human reviewer never sees.

Usage (manual):
    printf 'linux-image-6.1.0-13-amd64 6.1.55-1 amd64 U U 2 /tmp/x.deb\\n' \\
        | guard_check.py --policy-dir /etc/hobbyos/pkg-policy
      -> exit 1, message on stderr, no install

Exit codes: 0 allow, 1 policy violation, 2 environment/policy error.
"""

from __future__ import annotations

import argparse
import os
import re
import sys
from pathlib import Path


def read_list(path: Path) -> list[str]:
    if not path.exists():
        return []
    names: list[str] = []
    for raw in path.read_text().splitlines():
        line = raw.split(" #", 1)[0].strip()
        if not line or line.startswith("#"):
            continue
        names.append(line.split(" (=", 1)[0].strip())
    return names


def package_name(line: str) -> str | None:
    """Extract the package name from one apt pre-install line.

    Protocol v3 emits `pkg version arch ...`; v2 emits `pkg version arch file`.
    We take the first whitespace-separated token and validate it looks like a
    Debian package name, so a future protocol change fails loudly instead of
    silently matching nothing.
    """
    parts = line.split()
    if not parts:
        return None
    name = parts[0]
    if not re.fullmatch(r"[a-z0-9][a-z0-9+.-]+", name):
        raise ValueError(f"unparseable package line: {line!r}")
    return name


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--policy-dir", default="/etc/hobbyos/pkg-policy")
    ap.add_argument("--blocklist", default=None,
                    help="blocklist file (default: <policy-dir>/blocklist.txt, "
                         "then the copy next to this script)")
    ap.add_argument("--verbose", action="store_true")
    args = ap.parse_args()

    policy = Path(args.policy_dir)
    if args.blocklist:
        blocklist_path = Path(args.blocklist)
    else:
        candidates = [policy / "blocklist.txt",
                      Path(__file__).resolve().parent / "blocklist.txt"]
        blocklist_path = next((c for c in candidates if c.exists()), candidates[0])
    blocked = [re.compile(n) for n in read_list(blocklist_path)]
    hobbyos_allow = set(read_list(policy / "hobbyos-allow.txt"))
    ubuntu_allow = set(read_list(policy / "ubuntu-allow.txt"))
    local_allow = set(read_list(policy / "local-allow.txt"))
    allowed = hobbyos_allow | ubuntu_allow | local_allow

    if not blocked:
        print("guard_check: blocklist is empty/missing — refusing to gate on "
              "nothing", file=sys.stderr)
        return 2
    if not allowed:
        print("guard_check: no allowlist entries at all — refusing to gate on "
              "nothing", file=sys.stderr)
        return 2

    violations: list[str] = []
    for line in sys.stdin:
        line = line.strip()
        if not line:
            continue
        try:
            name = package_name(line)
        except ValueError as exc:
            print(f"guard_check: {exc}", file=sys.stderr)
            return 2
        if name is None:
            continue
        if args.verbose:
            print(f"guard_check: examining {name}", file=sys.stderr)
        for pat in blocked:
            if pat.fullmatch(name):
                violations.append(
                    f"{name}: blocked by policy rule /{pat.pattern}/ "
                    f"(Linux core / service / boot package)")
                break
        else:
            if name not in allowed:
                violations.append(
                    f"{name}: not in the HobbyOS or Ubuntu allowlist "
                    f"(add it to {policy}/local-allow.txt deliberately if it is safe)")

    if violations:
        print("guard_check: INSTALL ABORTED — HobbyOS package policy", file=sys.stderr)
        for v in violations:
            print("  " + v, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
