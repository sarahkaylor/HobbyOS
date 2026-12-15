#!/usr/bin/env python3
"""Deterministic synthetic payload fixtures for the tools/pkg host tests.

``make_fixtures`` walks the real manifests and writes a small, stable fake
payload for every ``src`` they reference, so ``build.py`` can be exercised
without building the OS. Used by the test suite and by
``tests/debian13_install_check.sh``.
"""

from __future__ import annotations

import os
import tomllib

HERE = os.path.dirname(os.path.abspath(__file__))
PKG_DIR = os.path.dirname(HERE)


def load_raw_manifests(manifests_dir: str | None = None) -> list[dict]:
    """Read every manifest as plain TOML (no build.py validation)."""
    manifests_dir = manifests_dir or os.path.join(PKG_DIR, "pkgs")
    manifests = []
    for name in sorted(os.listdir(manifests_dir)):
        if name.endswith(".toml"):
            with open(os.path.join(manifests_dir, name), "rb") as f:
                manifests.append(tomllib.load(f))
    return manifests


def fixture_path(src: str, arch: str, fixtures_root: str) -> str:
    return (
        src.replace("$OBJ_DIR", os.path.join(fixtures_root, "obj", arch))
        .replace("$REPO_ROOT", fixtures_root)
        .replace("$KEYS_DIR", os.path.join(fixtures_root, "keys"))
        .replace("$PKG_DIR", PKG_DIR)
    )


def make_fixtures(manifests: list[dict], fixtures_root: str) -> None:
    """Synthesize deterministic payloads for every ``src`` in every manifest."""
    import shutil

    shutil.rmtree(fixtures_root, ignore_errors=True)
    os.makedirs(os.path.join(fixtures_root, "keys"), exist_ok=True)
    for index, manifest in enumerate(manifests):
        for entry in manifest["files"]:
            tree = entry.get("tree_src")
            if tree:
                # A tree_src entry packages a whole directory; synthesize a
                # small deterministic tree for every target arch so build.py's
                # preflight finds it.
                for arch in ("arm64", "amd64", "all"):
                    troot = fixture_path(tree, arch, fixtures_root)
                    sub = os.path.join(troot, "sub")
                    os.makedirs(sub, exist_ok=True)
                    with open(os.path.join(troot, "TREE.TXT"), "w", encoding="utf-8") as f:
                        f.write(f"HBYOS-TEST-TREE\npackage={manifest['name']}\narch={arch}\n")
                    with open(os.path.join(sub, "NESTED.TXT"), "w", encoding="utf-8") as f:
                        f.write("nested fixture payload\n")
                continue
            src = entry.get("src")
            if not src:
                continue
            arches = ["arm64", "amd64", "all"] if "$OBJ_DIR" in src else ["shared"]
            for arch in arches:
                path = fixture_path(src, arch, fixtures_root)
                os.makedirs(os.path.dirname(path), exist_ok=True)
                body = (
                    f"HBYOS-TEST-PAYLOAD\npackage={manifest['name']}\n"
                    f"dest={entry['dest']}\narch={arch}\nindex={index}\n"
                ).encode()
                with open(path, "wb") as f:
                    f.write(body + bytes([0x41 + (index % 26)]) * (4096 + index * 137))
    # hobbyos-archive-keyring ships $KEYS_DIR/hobbyos-archive.gpg; tests use a
    # dummy stand-in. Real signing is exercised by repo.py's gpg path.
    with open(os.path.join(fixtures_root, "keys", "hobbyos-archive.gpg"), "wb") as f:
        f.write(
            b"-----BEGIN PGP PUBLIC KEY BLOCK-----\n\ntest-only\n"
            b"-----END PGP PUBLIC KEY BLOCK-----\n"
        )
