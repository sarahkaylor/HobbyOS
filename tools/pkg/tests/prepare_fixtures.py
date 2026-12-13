#!/usr/bin/env python3
"""Build the synthetic payload set and every .deb into ``DIR``.

    python3 tools/pkg/tests/prepare_fixtures.py /tmp/hobbyos-check

Produces ``DIR/fixtures`` (fake OS payloads) and ``DIR/debs`` (all packages for
both native architectures plus the arch-independent ones). Used by
``tests/debian13_install_check.sh``; the test suite builds its fixtures itself.
"""

from __future__ import annotations

import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
PKG_DIR = os.path.dirname(HERE)
sys.path.insert(0, HERE)

from pkg_fixtures import load_raw_manifests, make_fixtures  # noqa: E402


def main(argv: list[str]) -> int:
    if len(argv) != 2:
        print("usage: prepare_fixtures.py DIR", file=sys.stderr)
        return 2
    out = os.path.abspath(argv[1])
    fixtures = os.path.join(out, "fixtures")
    debs = os.path.join(out, "debs")
    manifests = load_raw_manifests(os.path.join(PKG_DIR, "pkgs"))
    make_fixtures(manifests, fixtures)
    cmd = [
        sys.executable,
        os.path.join(PKG_DIR, "build.py"),
        "--repo-root", fixtures,
        "--keys-dir", os.path.join(fixtures, "keys"),
        "--out-dir", debs,
        "--arch", "both",
        "--arch", "all",
    ]
    proc = subprocess.run(cmd, check=False)
    if proc.returncode != 0:
        print(f"prepare_fixtures: build.py failed (rc={proc.returncode})", file=sys.stderr)
        return proc.returncode
    print(debs)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
