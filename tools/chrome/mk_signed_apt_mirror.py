#!/usr/bin/env python3
"""Build and optionally serve a signed DEB822 APT mirror for Gate C5 auto-update tests.

Replicates Google's exact official DEB822 repository layout:
  Origin: Google LLC
  Label: Google
  Suite: stable
  Codename: stable
  Architectures: amd64 arm64
  Components: main

Generates a dedicated GPG signing keypair (gpg --batch), signs both `InRelease`
(clearsigned) and `Release.gpg` (detached), exports the binary keyring
`mirror.gpg` + DEB822 `mirror.sources`, and supports deterministic tampering
(`--tamper inrelease|release-gpg|packages`) for the mandatory negative GPG
verification test!

Can also synthesize a valid N-1 versioned copy of an official Chrome .deb (or
lightweight test .deb) so Gate C5 N-1 -> N upgrade testing is 100% reproducible
regardless of Google's release schedule.
"""

from __future__ import annotations

import argparse
import gzip
import hashlib
import http.server
import os
import shutil
import socketserver
import subprocess
import sys
import tempfile
import time


def file_hashes(path: str) -> tuple[int, str, str, str]:
    md5 = hashlib.md5()
    sha1 = hashlib.sha1()
    sha256 = hashlib.sha256()
    size = 0
    with open(path, "rb") as f:
        while True:
            chunk = f.read(1024 * 1024)
            if not chunk:
                break
            size += len(chunk)
            md5.update(chunk)
            sha1.update(chunk)
            sha256.update(chunk)
    return size, md5.hexdigest(), sha1.hexdigest(), sha256.hexdigest()


def run_gpg(gnupghome: str, args: list[str], input_bytes: bytes | None = None) -> bytes:
    env = os.environ.copy()
    env["GNUPGHOME"] = gnupghome
    r = subprocess.run(
        ["gpg", "--batch", "--yes", "--no-tty"] + args,
        env=env,
        input=input_bytes,
        capture_output=True,
    )
    if r.returncode != 0:
        raise RuntimeError(f"gpg {' '.join(args)} failed: {r.stderr.decode(errors='replace')}")
    return r.stdout


def ensure_gpg_key(gnupghome: str, keyring_out: str) -> str:
    os.makedirs(gnupghome, mode=0o700, exist_ok=True)
    os.chmod(gnupghome, 0o700)
    fpr_file = os.path.join(gnupghome, "key.fpr")
    if os.path.exists(fpr_file) and os.path.exists(keyring_out):
        return open(fpr_file).read().strip()

    batch = b"""Key-Type: RSA
Key-Length: 3072
Name-Real: HobbyOS Local Chrome Mirror Signing Key
Name-Email: chrome-mirror@hobbyos.local
Expire-Date: 0
%no-protection
%commit
"""
    run_gpg(gnupghome, ["--gen-key"], input_bytes=batch)
    out = run_gpg(gnupghome, ["--list-secret-keys", "--with-colons"]).decode()
    fpr = ""
    for line in out.splitlines():
        if line.startswith("fpr:"):
            fpr = line.split(":")[9]
            break
    if not fpr:
        raise RuntimeError("failed to extract generated GPG fingerprint")
    with open(fpr_file, "w") as f:
        f.write(fpr + "\n")
    pub = run_gpg(gnupghome, ["--export", fpr])
    with open(keyring_out, "wb") as f:
        f.write(pub)
    os.chmod(keyring_out, 0o644)
    return fpr


def synthesize_n_minus_1_deb(src_deb: str, out_deb: str, new_version: str) -> str:
    """Repackage a .deb with a slightly lower Version string (preserving full binary payload)."""
    with tempfile.TemporaryDirectory(prefix="hb_repack_") as td:
        ex = os.path.join(td, "pkg")
        subprocess.run(["dpkg-deb", "-R", src_deb, ex], check=True)
        ctrl = os.path.join(ex, "DEBIAN", "control")
        lines = open(ctrl, encoding="utf-8").read().splitlines()
        out_lines = []
        replaced = False
        for ln in lines:
            if ln.startswith("Version:"):
                out_lines.append(f"Version: {new_version}")
                replaced = True
            else:
                out_lines.append(ln)
        if not replaced:
            raise RuntimeError("No Version: field in control file")
        with open(ctrl, "w", encoding="utf-8") as f:
            f.write("\n".join(out_lines) + "\n")
        # Use fast gzip compression so repackaging a 150MB Chrome .deb takes seconds;
        # --root-owner-group keeps root:root ownership when run non-root and DEVNULL keeps stdout clean.
        subprocess.run(
            ["dpkg-deb", "--root-owner-group", "-Zgzip", "-z1", "-b", ex, out_deb],
            check=True,
            stdout=subprocess.DEVNULL,
        )
    return out_deb


def decrement_version(ver: str) -> str:
    """Compute a strictly lower dpkg version than `ver` (e.g. 158.0.8127.107-1 -> 158.0.8127.106-1)."""
    main, _, rev = ver.partition("-")
    parts = main.split(".")
    for i in range(len(parts) - 1, -1, -1):
        if parts[i].isdigit() and int(parts[i]) > 0:
            parts[i] = str(int(parts[i]) - 1)
            return ".".join(parts) + (f"-{rev}" if rev else "")
    return f"0~{ver}"


def make_synthetic_test_deb(out_deb: str, arch: str, version: str) -> None:
    """Create a tiny valid google-chrome-stable-shaped .deb for fast harness self-tests."""
    with tempfile.TemporaryDirectory(prefix="hb_syndeb_") as td:
        pkg = os.path.join(td, "pkg")
        os.makedirs(os.path.join(pkg, "DEBIAN"), exist_ok=True)
        os.makedirs(os.path.join(pkg, "opt", "google", "chrome"), exist_ok=True)
        os.makedirs(os.path.join(pkg, "usr", "bin"), exist_ok=True)
        with open(os.path.join(pkg, "DEBIAN", "control"), "w") as f:
            f.write(
                f"Package: hobbyos-chrome-testpkg\n"
                f"Version: {version}\n"
                f"Architecture: {arch}\n"
                f"Maintainer: HobbyOS Test <test@hobbyos.local>\n"
                f"Description: Synthetic Chrome auto-update verification package\n"
            )
        bin_p = os.path.join(pkg, "opt", "google", "chrome", "hobbyos-test-version")
        with open(bin_p, "w") as f:
            f.write(f"#!/bin/sh\necho 'Google Chrome {version}'\n")
        os.chmod(bin_p, 0o755)
        os.symlink("/opt/google/chrome/hobbyos-test-version",
                   os.path.join(pkg, "usr", "bin", "hobbyos-chrome-testpkg"))
        subprocess.run(
            ["dpkg-deb", "--root-owner-group", "-Zgzip", "-b", pkg, out_deb],
            check=True,
            stdout=subprocess.DEVNULL,
        )


def build_repo(repo_dir: str, gnupghome: str, debs: list[str], arches: list[str], uri_base: str) -> None:
    os.makedirs(repo_dir, exist_ok=True)
    keyring = os.path.join(repo_dir, "mirror.gpg")
    fpr = ensure_gpg_key(gnupghome, keyring)

    pool_dir = os.path.join(repo_dir, "pool", "main")
    os.makedirs(pool_dir, exist_ok=True)
    # Clear old pool entries so switching N-1 -> N is clean
    for fn in os.listdir(pool_dir):
        if fn.endswith(".deb"):
            os.unlink(os.path.join(pool_dir, fn))

    deb_by_arch: dict[str, list[str]] = {a: [] for a in arches}
    for d in debs:
        arch = subprocess.check_output(["dpkg-deb", "-f", d, "Architecture"], text=True).strip()
        dst = os.path.join(pool_dir, os.path.basename(d))
        shutil.copy2(d, dst)
        if arch == "all":
            for a in arches:
                deb_by_arch[a].append(dst)
        else:
            deb_by_arch.setdefault(arch, []).append(dst)
            if arch not in arches:
                arches.append(arch)

    dist_dir = os.path.join(repo_dir, "dists", "stable")
    os.makedirs(dist_dir, exist_ok=True)
    rel_files: list[str] = []

    for arch in sorted(set(arches)):
        bdir = os.path.join(dist_dir, "main", f"binary-{arch}")
        os.makedirs(bdir, exist_ok=True)
        stanzas: list[str] = []
        for deb_path in sorted(deb_by_arch.get(arch, [])):
            ctrl = subprocess.check_output(["dpkg-deb", "-f", deb_path], text=True).strip()
            sz, md5, sha1, sha256 = file_hashes(deb_path)
            rel_deb = os.path.relpath(deb_path, repo_dir).replace("\\", "/")
            stanza = (
                f"{ctrl}\n"
                f"Filename: {rel_deb}\n"
                f"Size: {sz}\n"
                f"MD5sum: {md5}\n"
                f"SHA1: {sha1}\n"
                f"SHA256: {sha256}\n"
            )
            stanzas.append(stanza)
        pkgs_text = ("\n".join(stanzas) + ("\n" if stanzas else "")).encode("utf-8")
        pkgs_path = os.path.join(bdir, "Packages")
        pkgs_gz = os.path.join(bdir, "Packages.gz")
        with open(pkgs_path, "wb") as f:
            f.write(pkgs_text)
        with gzip.open(pkgs_gz, "wb") as f:
            f.write(pkgs_text)
        bin_rel = os.path.join(bdir, "Release")
        with open(bin_rel, "w", encoding="utf-8") as f:
            f.write(f"Archive: stable\nComponent: main\nOrigin: Google LLC\nLabel: Google\nArchitecture: {arch}\n")
        rel_files.extend([
            f"main/binary-{arch}/Packages",
            f"main/binary-{arch}/Packages.gz",
            f"main/binary-{arch}/Release",
        ])

    date_str = time.strftime("%a, %d %b %Y %H:%M:%S UTC", time.gmtime())
    md5_lines, sha1_lines, sha256_lines = [], [], []
    for rf in sorted(rel_files):
        sz, md5, sha1, sha256 = file_hashes(os.path.join(dist_dir, rf))
        md5_lines.append(f" {md5} {sz:16d} {rf}")
        sha1_lines.append(f" {sha1} {sz:16d} {rf}")
        sha256_lines.append(f" {sha256} {sz:16d} {rf}")

    release_content = (
        f"Origin: Google LLC\n"
        f"Label: Google\n"
        f"Suite: stable\n"
        f"Codename: stable\n"
        f"Version: 1.0\n"
        f"Date: {date_str}\n"
        f"Architectures: {' '.join(sorted(set(arches)))}\n"
        f"Components: main\n"
        f"Description: HobbyOS Local Signed Google Chrome Mirror\n"
        f"MD5Sum:\n" + "\n".join(md5_lines) + "\n"
        f"SHA1:\n" + "\n".join(sha1_lines) + "\n"
        f"SHA256:\n" + "\n".join(sha256_lines) + "\n"
    ).encode("utf-8")

    rel_path = os.path.join(dist_dir, "Release")
    inrel_path = os.path.join(dist_dir, "InRelease")
    relgpg_path = os.path.join(dist_dir, "Release.gpg")
    with open(rel_path, "wb") as f:
        f.write(release_content)

    # Clear-signed InRelease and detached Release.gpg
    for p in (inrel_path, relgpg_path):
        if os.path.exists(p):
            os.unlink(p)
    run_gpg(gnupghome, ["--digest-algo", "SHA256", "-u", fpr, "--clearsign", "-o", inrel_path, rel_path])
    run_gpg(gnupghome, ["--digest-algo", "SHA256", "-u", fpr, "-abs", "-o", relgpg_path, rel_path])

    # Write matching DEB822 .sources template
    sources_path = os.path.join(repo_dir, "google-chrome-local.sources")
    with open(sources_path, "w", encoding="utf-8") as f:
        f.write(
            f"Types: deb\n"
            f"URIs: {uri_base}\n"
            f"Suites: stable\n"
            f"Components: main\n"
            f"Architectures: {' '.join(sorted(set(arches)))}\n"
            f"Signed-By: /usr/share/keyrings/hobbyos-chrome-mirror.gpg\n"
        )
    print(f"[apt-mirror] built signed repo in {repo_dir} (arches={arches}, debs={len(debs)}, key={fpr[-16:]})")


def tamper_repo(repo_dir: str, mode: str) -> None:
    dist_dir = os.path.join(repo_dir, "dists", "stable")
    if mode == "inrelease":
        for name in ("InRelease", "Release.gpg"):
            p = os.path.join(dist_dir, name)
            data = bytearray(open(p, "rb").read())
            # Flip a byte inside the signed payload / signature body
            idx = len(data) // 2
            data[idx] = ord("X") if data[idx] != ord("X") else ord("Y")
            with open(p, "wb") as f:
                f.write(data)
        print(f"[apt-mirror] tampered InRelease + Release.gpg in {dist_dir}")
    elif mode == "packages":
        for root, _, files in os.walk(dist_dir):
            for fn in files:
                if fn == "Packages":
                    p = os.path.join(root, fn)
                    with open(p, "ab") as f:
                        f.write(b"\n# TAMPERED\n")
        print(f"[apt-mirror] tampered Packages checksum in {dist_dir}")
    else:
        raise ValueError(f"unknown tamper mode: {mode}")


def serve_repo(repo_dir: str, bind: str, port: int) -> None:
    class QuietHandler(http.server.SimpleHTTPRequestHandler):
        def __init__(self, *a, **kw):
            super().__init__(*a, directory=repo_dir, **kw)

        def log_message(self, fmt, *a):
            sys.stdout.write(f"[apt-mirror-http] {self.address_string()} {fmt % a}\n")
            sys.stdout.flush()

    socketserver.TCPServer.allow_reuse_address = True
    with socketserver.TCPServer((bind, port), QuietHandler) as httpd:
        print(f"[apt-mirror] serving {repo_dir} at http://{bind}:{port}/", flush=True)
        httpd.serve_forever()


def main() -> int:
    ap = argparse.ArgumentParser(description="Signed DEB822 APT mirror builder/server for Gate C5")
    ap.add_argument("--repo-dir", required=True, help="Output repository directory")
    ap.add_argument("--gnupghome", help="GPG home dir (default: <repo-dir>/.gnupg)")
    ap.add_argument("--deb", action="append", default=[], help=".deb file(s) to publish (repeatable)")
    ap.add_argument("--arch", action="append", default=[], help="Architectures to include (default: amd64, arm64)")
    ap.add_argument("--uri", default="http://127.0.0.1:18080/", help="URI written into google-chrome-local.sources")
    ap.add_argument("--make-n-minus-1", nargs=2, metavar=("SRC_DEB", "OUT_DEB"),
                    help="Synthesize a valid N-1 versioned .deb from SRC_DEB into OUT_DEB and print N-1 version")
    ap.add_argument("--make-synthetic-deb", nargs=3, metavar=("OUT_DEB", "ARCH", "VERSION"),
                    help="Create a small synthetic .deb for fast harness self-testing")
    ap.add_argument("--tamper", choices=["inrelease", "packages"],
                    help="Tamper with signed metadata in --repo-dir (negative security test)")
    ap.add_argument("--serve", action="store_true", help="Serve --repo-dir over HTTP")
    ap.add_argument("--bind", default="127.0.0.1", help="HTTP bind address (default 127.0.0.1)")
    ap.add_argument("--port", type=int, default=18080, help="HTTP port (default 18080)")
    args = ap.parse_args()

    if args.make_n_minus_1:
        src, dst = args.make_n_minus_1
        ver = subprocess.check_output(["dpkg-deb", "-f", src, "Version"], text=True).strip()
        n1 = decrement_version(ver)
        synthesize_n_minus_1_deb(src, dst, n1)
        print(n1)
        return 0

    if args.make_synthetic_deb:
        dst, arch, ver = args.make_synthetic_deb
        make_synthetic_test_deb(dst, arch, ver)
        print(dst)
        return 0

    if args.tamper:
        tamper_repo(args.repo_dir, args.tamper)
        return 0

    gnupghome = args.gnupghome or os.path.join(args.repo_dir, ".gnupg")
    arches = args.arch or ["amd64", "arm64"]
    if args.deb:
        build_repo(args.repo_dir, gnupghome, args.deb, arches, args.uri)
    if args.serve:
        serve_repo(args.repo_dir, args.bind, args.port)
    return 0


if __name__ == "__main__":
    sys.exit(main())
