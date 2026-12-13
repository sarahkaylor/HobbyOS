#!/usr/bin/env python3
"""repo.py - assemble (and optionally sign) a HobbyOS Debian archive.

Produces the Debian archive layout from ``docs/pkg-repo-plan.md`` section 2.2::

    dists/stable/
      InRelease                     (clearsigned, primary)
      Release, Release.gpg          (detached, for older clients)
      main/binary-amd64/Packages{,.gz,.xz}
      main/binary-arm64/Packages{,.gz,.xz}
      hobbyos/binary-all/Packages{,.gz,.xz}
      ...
    pool/
      main/h/hobbyos-base/hobbyos-base_1.0.0-1_all.deb
      hobbyos/h/hobbyos-browser/hobbyos-browser_1.0.0-1_arm64.deb

The output is deterministic for a fixed set of inputs and a fixed ``--date``:
packages are sorted by (name, version), hash lists are sorted by path, and
``Packages.gz``/``Packages.xz`` are written with fixed gzip mtime / xz preset.
Signatures are the one exception (OpenPGP signatures carry a creation time).

Signing key: ``$HOBBYOS_GPGHOME`` (default ``tools/pkg/keys/gnupg``, gitignored),
``--key-id``, ``--gen-key`` to create the long-lived RSA-4096 archive key, and
``--keyring-out`` to export the public half. ``--no-sign`` exists for host tests
only and prints a loud warning.

Usage::

    python3 tools/pkg/repo.py --deb-dir obj/pkg --repo-dir obj/repo \\
        --keyring-out tools/pkg/keys/hobbyos-archive.gpg
    python3 tools/pkg/repo.py --deb obj/pkg/*.deb --repo-dir obj/repo --no-sign
"""

from __future__ import annotations

import argparse
import os
import shutil
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from pkgcommon import (  # noqa: E402
    PkgError,
    deb_control,
    file_hashes,
    gzip_bytes,
    render_control,
    repo_path_for,
    require_tool,
    xz_bytes,
)

try:
    import tomllib
except ModuleNotFoundError:  # pragma: no cover
    sys.exit("repo.py: Python >= 3.11 is required (tomllib)")

PKG_DIR = os.path.dirname(os.path.abspath(__file__))
REPO_ROOT = os.path.dirname(os.path.dirname(PKG_DIR))
DEFAULT_MANIFESTS = os.path.join(PKG_DIR, "pkgs")
DEFAULT_GPG_HOME = os.environ.get("HOBBYOS_GPGHOME") or os.path.join(PKG_DIR, "keys", "gnupg")
DEFAULT_ARCHITECTURES = ("amd64", "arm64", "all")
DEFAULT_COMPONENTS = ("main", "hobbyos")
DEFAULT_SOURCE_DATE_EPOCH = 1767225600  # 2026-01-01T00:00:00Z

#: Field order for a Packages stanza: the package's own control fields first, then
#: the archive bookkeeping fields apt needs.
TRAILING_FIELDS = ("Filename", "Size", "MD5sum", "SHA1", "SHA256")


class RepoError(PkgError):
    """Archive assembly failed."""


# --------------------------------------------------------------------------------------
# Component resolution
# --------------------------------------------------------------------------------------


def manifest_components(manifests_dirs) -> dict[str, str]:
    """Map package name -> component from the in-tree manifests (if present)."""
    if isinstance(manifests_dirs, str):
        manifests_dirs = [manifests_dirs]
    mapping: dict[str, str] = {}
    for manifests_dir in manifests_dirs:
        if not os.path.isdir(manifests_dir):
            continue
        for filename in sorted(os.listdir(manifests_dir)):
            if not filename.endswith(".toml"):
                continue
            try:
                with open(os.path.join(manifests_dir, filename), "rb") as f:
                    data = tomllib.load(f)
            except (OSError, tomllib.TOMLDecodeError):
                continue
            name = data.get("name")
            component = data.get("component", "main")
            if isinstance(name, str) and isinstance(component, str):
                mapping[name] = component
    return mapping


def ordered_components(components: list[str]) -> list[str]:
    """Canonical component order for Release: main, hobbyos, then others sorted."""
    preferred = [c for c in DEFAULT_COMPONENTS if c in components]
    return preferred + sorted(set(components) - set(preferred))


def collect_debs(deb_args: list[str], deb_dirs: list[str]) -> list[str]:
    paths: list[str] = []
    for path in deb_args:
        paths.append(path)
    for directory in deb_dirs:
        if not os.path.isdir(directory):
            raise RepoError(f"--deb-dir {directory!r} is not a directory")
        for name in sorted(os.listdir(directory)):
            if name.endswith(".deb"):
                paths.append(os.path.join(directory, name))
    resolved: list[str] = []
    for path in paths:
        if not os.path.isfile(path):
            raise RepoError(f"missing .deb: {path}")
        resolved.append(os.path.abspath(path))
    if not resolved:
        raise RepoError("no .deb inputs given (use --deb FILE or --deb-dir DIR)")
    return sorted(set(resolved))


# --------------------------------------------------------------------------------------
# Index assembly
# --------------------------------------------------------------------------------------


def package_stanza(deb_path: str, filename: str) -> tuple[dict[str, str], str, str]:
    """Return ``(control_fields, arch, stanza_text)`` for one .deb."""
    control = deb_control(deb_path)
    arch = control.get("Architecture", "")
    if not arch:
        raise RepoError(f"{deb_path}: no Architecture field")
    size, md5, sha1, sha256 = file_hashes(deb_path)
    fields = dict(control)
    fields["Filename"] = filename
    fields["Size"] = str(size)
    fields["MD5sum"] = md5
    fields["SHA1"] = sha1
    fields["SHA256"] = sha256
    order = [key for key in control if key not in TRAILING_FIELDS] + list(TRAILING_FIELDS)
    return control, arch, render_control(fields, order)


def index_packages(stanzas: list[tuple[dict[str, str], str, str]], arch: str) -> str:
    """Render a Packages index for one ``binary-<arch>`` directory."""
    selected = []
    for control, pkg_arch, text in stanzas:
        if pkg_arch == arch or (arch != "all" and pkg_arch == "all"):
            selected.append((control.get("Package", ""), control.get("Version", ""), text))
    selected.sort(key=lambda item: (item[0], item[1]))
    if not selected:
        return ""
    return "\n".join(text.rstrip("\n") + "\n" for _name, _version, text in selected)


def write_indices(binary_dir: str, packages_text: str) -> list[str]:
    """Write Packages{,.gz,.xz} + the per-arch Release file; return relative names."""
    os.makedirs(binary_dir, exist_ok=True)
    data = packages_text.encode("utf-8")
    written: list[str] = []
    with open(os.path.join(binary_dir, "Packages"), "wb") as f:
        f.write(data)
    written.append("Packages")
    with open(os.path.join(binary_dir, "Packages.gz"), "wb") as f:
        f.write(gzip_bytes(data))
    written.append("Packages.gz")
    with open(os.path.join(binary_dir, "Packages.xz"), "wb") as f:
        f.write(xz_bytes(data))
    written.append("Packages.xz")
    return written


def write_binary_release(binary_dir: str, component: str, arch: str) -> None:
    text = (
        "Archive: stable\n"
        f"Component: {component}\n"
        "Origin: HobbyOS\n"
        "Label: HobbyOS\n"
        f"Architecture: {arch}\n"
    )
    with open(os.path.join(binary_dir, "Release"), "w", encoding="utf-8") as f:
        f.write(text)
    os.chmod(os.path.join(binary_dir, "Release"), 0o644)


def resolve_date(value: str | None) -> str:
    """Return an RFC 2822-ish UTC date; fixed by default so indexes are reproducible."""
    if value and value.lower() != "now":
        return value
    if value is None:
        epoch = os.environ.get("SOURCE_DATE_EPOCH")
        stamp = int(epoch) if epoch and epoch.isdigit() else DEFAULT_SOURCE_DATE_EPOCH
        return time.strftime("%a, %d %b %Y %H:%M:%S UTC", time.gmtime(stamp))
    return time.strftime("%a, %d %b %Y %H:%M:%S UTC", time.gmtime())


# --------------------------------------------------------------------------------------
# Landing page
# --------------------------------------------------------------------------------------

def write_index_page(repo_dir: str, components: list[str], architectures: list[str],
                     records: list[dict], base_path: str) -> str:
    """Write `index.html` at the archive root.

    Why: `autoindex off` + `try_files $uri =404` makes a directory request 404,
    so /hobbyos/ looked broken even though every file under it was fine.  A
    generated page is better than a listing — it tells a human the apt line and
    the key URL, and it cannot be confused with the machine-readable indexes.
    """
    import html

    rows = []
    for record in records:
        control, arch = record["control"], record["arch"]
        name = control.get("Package", "")
        ver = control.get("Version", "")
        rows.append((control.get("Section", ""), name, arch, ver,
                     control.get("Description", "").splitlines()[0] if control.get("Description") else ""))
    rows.sort()

    def esc(v: str) -> str:
        return html.escape(v, quote=True)

    body_rows = "\n".join(
        f"      <tr><td><code>{esc(n)}</code></td><td>{esc(a)}</td><td>{esc(v)}</td>"
        f"<td>{esc(s)}</td><td>{esc(d)}</td></tr>"
        for s, n, a, v, d in rows
    )
    page = f"""<!DOCTYPE html>
<html lang="en">
<head>
<meta charset="utf-8">
<title>HobbyOS package archive</title>
<style>
  body {{ font: 15px/1.5 system-ui, sans-serif; margin: 2rem auto; max-width: 60rem; padding: 0 1rem; }}
  code, pre {{ background: #f2f2f2; padding: .1rem .3rem; border-radius: 3px; }}
  pre {{ padding: .7rem; overflow-x: auto; }}
  table {{ border-collapse: collapse; width: 100%; }}
  th, td {{ text-align: left; padding: .3rem .5rem; border-bottom: 1px solid #ddd; }}
  th {{ background: #fafafa; }}
  .muted {{ color: #666; }}
</style>
</head>
<body>
<h1>HobbyOS package archive</h1>
<p>Signed APT archive for HobbyOS (<code>Origin: HobbyOS</code>, suite <code>stable</code>,
components <code>{esc(" ".join(components))}</code>,
architectures <code>{esc(" ".join(architectures))}</code>).
This page is a convenience for humans; apt uses the indexes under
<a href="dists/stable/Release"><code>dists/stable/</code></a>.</p>

<h2>Use it</h2>
<pre>curl -fsSL http://&lt;this-host&gt;/{esc(base_path)}/hobbyos-archive.gpg \\
  | sudo tee /usr/share/keyrings/hobbyos-archive.gpg &gt;/dev/null

echo 'deb [signed-by=/usr/share/keyrings/hobbyos-archive.gpg] http://&lt;this-host&gt;/{esc(base_path)} stable main hobbyos' \\
  | sudo tee /etc/apt/sources.list.d/hobbyos.list
sudo apt-get update</pre>
<p class="muted">The keyring is also shipped by the <code>hobbyos-archive-keyring</code>
package, so a HobbyOS image can bootstrap trust from the archive alone.</p>

<h2>Contents</h2>
<table>
  <thead><tr><th>Package</th><th>Arch</th><th>Version</th><th>Section</th><th>Description</th></tr></thead>
  <tbody>
{body_rows}
  </tbody>
</table>
<p class="muted">Generated by <code>tools/pkg/repo.py</code>; {len(records)} package stanza(s).</p>
</body>
</html>
"""
    path = os.path.join(repo_dir, "index.html")
    with open(path, "w", encoding="utf-8") as f:
        f.write(page)
    os.chmod(path, 0o644)
    return path


# --------------------------------------------------------------------------------------
# Signing
# --------------------------------------------------------------------------------------


def gpg_run(home: str, args: list[str], input_bytes: bytes | None = None) -> bytes:
    env = os.environ.copy()
    env["GNUPGHOME"] = home
    command = ["gpg", "--batch", "--yes", "--no-tty", "--pinentry-mode", "loopback"] + args
    proc = subprocess.run(command, env=env, input=input_bytes, capture_output=True)
    if proc.returncode != 0 and b"gpg-agent" in proc.stderr:
        # A fresh GNUPGHOME can race the agent's first startup ("can't connect to
        # the gpg-agent"); launch it explicitly and retry once.
        subprocess.run(["gpgconf", "--launch", "gpg-agent"], env=env, capture_output=True)
        time.sleep(0.2)
        proc = subprocess.run(command, env=env, input=input_bytes, capture_output=True)
    if proc.returncode != 0:
        raise RepoError(
            f"gpg {' '.join(args)} failed: {proc.stderr.decode(errors='replace').strip()}"
        )
    return proc.stdout


def ensure_gpg_home(home: str) -> None:
    os.makedirs(home, mode=0o700, exist_ok=True)
    os.chmod(home, 0o700)
    if len(os.path.join(home, "S.gpg-agent").encode()) > 100:
        print(
            f"repo.py: WARNING: GNUPGHOME {home} is long; gpg-agent's unix socket "
            "may exceed the platform limit (use a shorter path, e.g. /tmp/...)",
            file=sys.stderr,
        )
    # Start the agent against this home up front; see the retry note in gpg_run.
    env = os.environ.copy()
    env["GNUPGHOME"] = home
    subprocess.run(["gpgconf", "--launch", "gpg-agent"], env=env, capture_output=True)


def secret_key_fingerprint(home: str, key_id: str | None = None) -> str | None:
    """Return the signing key fingerprint, honouring ``--key-id`` if given."""
    args = ["--list-secret-keys", "--with-colons"]
    if key_id:
        args.append(key_id)
    try:
        out = gpg_run(home, args).decode(errors="replace")
    except RepoError:
        return None
    for line in out.splitlines():
        if line.startswith("fpr:"):
            return line.split(":")[9]
    return None


def generate_key(home: str) -> str:
    """Create the long-lived HobbyOS archive signing key (RSA-4096, no expiry)."""
    batch = (
        "Key-Type: RSA\n"
        "Key-Length: 4096\n"
        "Key-Usage: sign\n"
        "Name-Real: HobbyOS Archive Signing Key\n"
        "Name-Email: archive@hobbyos.local\n"
        "Expire-Date: 0\n"
        "%no-protection\n"
        "%commit\n"
    ).encode()
    gpg_run(home, ["--gen-key"], input_bytes=batch)
    fingerprint = secret_key_fingerprint(home)
    if not fingerprint:
        raise RepoError("gpg key generation succeeded but no secret key was found")
    return fingerprint


def export_keyring(home: str, key_id: str, out_path: str) -> str:
    """Export the public half of the archive key (binary keyring, mode 0644)."""
    data = gpg_run(home, ["--export", key_id])
    if not data:
        raise RepoError(f"gpg --export {key_id} produced no key material")
    parent = os.path.dirname(os.path.abspath(out_path))
    if parent:
        os.makedirs(parent, exist_ok=True)
    with open(out_path, "wb") as f:
        f.write(data)
    os.chmod(out_path, 0o644)
    return out_path


def sign_release(home: str, key_id: str, dist_dir: str) -> tuple[str, str]:
    """Write clearsigned InRelease and detached Release.gpg; return their paths."""
    release = os.path.join(dist_dir, "Release")
    inrelease = os.path.join(dist_dir, "InRelease")
    release_gpg = os.path.join(dist_dir, "Release.gpg")
    for path in (inrelease, release_gpg):
        if os.path.exists(path):
            os.unlink(path)
    gpg_run(
        home,
        ["--digest-algo", "SHA256", "-u", key_id, "--clearsign", "-o", inrelease, release],
    )
    gpg_run(
        home,
        ["--digest-algo", "SHA256", "-u", key_id, "-abs", "-o", release_gpg, release],
    )
    for path in (inrelease, release_gpg):
        os.chmod(path, 0o644)
    return inrelease, release_gpg


# --------------------------------------------------------------------------------------
# Main assembly
# --------------------------------------------------------------------------------------


def build_repo(args: argparse.Namespace) -> dict:
    debs = collect_debs(args.deb, args.deb_dir)
    architectures = [a for a in args.architectures.replace(",", " ").split() if a]
    if not architectures:
        raise RepoError("--architectures must not be empty")

    component_map = manifest_components(args.manifests or [DEFAULT_MANIFESTS])
    for spec in args.component_for or []:
        name, sep, component = spec.partition("=")
        if not sep or not name.strip() or not component.strip():
            raise RepoError(f"--component-for expects NAME=COMPONENT, got {spec!r}")
        component_map[name.strip()] = component.strip()

    stanzas: list[dict] = []
    by_component: dict[str, list[str]] = {}
    for deb_path in debs:
        control = deb_control(deb_path)
        name = control.get("Package", "")
        if not name:
            raise RepoError(f"{deb_path}: no Package field")
        arch = control.get("Architecture", "")
        if arch not in architectures:
            raise RepoError(
                f"{deb_path}: Architecture {arch!r} is not in "
                f"--architectures ({' '.join(architectures)})"
            )
        component = component_map.get(name, args.component)
        if component not in args.components:
            raise RepoError(
                f"{name}: component {component!r} not in --components "
                f"({' '.join(args.components)})"
            )
        by_component.setdefault(component, []).append(deb_path)
        stanzas.append({"control": control, "arch": arch, "path": deb_path, "component": component})

    # Clean out any previous archive so stale pool files or indices cannot survive.
    for subdir in ("pool", "dists"):
        target = os.path.join(args.repo_dir, subdir)
        if os.path.isdir(target):
            if not args.no_clean:
                shutil.rmtree(target)

    dist_dir = os.path.join(args.repo_dir, "dists", "stable")
    os.makedirs(dist_dir, exist_ok=True)

    # Copy every .deb into its pool location and render its Packages stanza once.
    for record in stanzas:
        name = record["control"]["Package"]
        pool_dir = os.path.join(args.repo_dir, repo_path_for(name, record["component"]))
        os.makedirs(pool_dir, exist_ok=True)
        basename = os.path.basename(record["path"])
        target = os.path.join(pool_dir, basename)
        shutil.copyfile(record["path"], target)
        os.chmod(target, 0o644)
        filename = os.path.relpath(target, args.repo_dir).replace(os.sep, "/")
        record["stanza"] = package_stanza(record["path"], filename)[2]

    # Per-component/arch indices.
    components = ordered_components([c for c in args.components if by_component.get(c)])
    release_files: list[str] = []
    for component in sorted(components):
        component_stanzas = [
            (record["control"], record["arch"], record["stanza"])
            for record in stanzas
            if record["component"] == component
        ]
        for arch in sorted(architectures):
            binary_rel = f"{component}/binary-{arch}"
            binary_dir = os.path.join(dist_dir, binary_rel)
            packages_text = index_packages(component_stanzas, arch)
            for name in write_indices(binary_dir, packages_text):
                release_files.append(f"{binary_rel}/{name}")
            write_binary_release(binary_dir, component, arch)
            release_files.append(f"{binary_rel}/Release")

    # Top-level Release with hashes over every index file.
    md5_lines, sha1_lines, sha256_lines = [], [], []
    for rel in sorted(release_files):
        path = os.path.join(dist_dir, rel)
        size, md5, sha1, sha256 = file_hashes(path)
        md5_lines.append(f" {md5} {size:16d} {rel}")
        sha1_lines.append(f" {sha1} {size:16d} {rel}")
        sha256_lines.append(f" {sha256} {size:16d} {rel}")

    release_text = (
        "Origin: HobbyOS\n"
        "Label: HobbyOS\n"
        "Suite: stable\n"
        "Codename: stable\n"
        "Version: 1.0\n"
        f"Date: {resolve_date(args.date)}\n"
        f"Architectures: {' '.join(architectures)}\n"
        f"Components: {' '.join(components)}\n"
        "Description: HobbyOS package archive (stable)\n"
        "MD5Sum:\n" + "\n".join(md5_lines) + "\n"
        "SHA1:\n" + "\n".join(sha1_lines) + "\n"
        "SHA256:\n" + "\n".join(sha256_lines) + "\n"
    )
    release_path = os.path.join(dist_dir, "Release")
    with open(release_path, "w", encoding="utf-8") as f:
        f.write(release_text)
    os.chmod(release_path, 0o644)

    fingerprint = ""
    if args.no_sign:
        for stale in ("InRelease", "Release.gpg"):
            path = os.path.join(dist_dir, stale)
            if os.path.exists(path):
                os.unlink(path)
        print(
            "repo.py: WARNING: --no-sign: archive metadata is UNSIGNED "
            "(host tests only; never deploy this)",
            file=sys.stderr,
        )
    else:
        require_tool("gpg")
        ensure_gpg_home(args.gpg_home)
        fingerprint = secret_key_fingerprint(args.gpg_home, args.key_id)
        if not fingerprint and args.gen_key:
            fingerprint = generate_key(args.gpg_home)
        if not fingerprint:
            raise RepoError(
                "no archive signing key found in "
                f"{args.gpg_home}; run with --gen-key once, or set "
                "HOBBYOS_GPGHOME / --key-id"
            )
        sign_release(args.gpg_home, fingerprint, dist_dir)
        if args.keyring_out:
            export_keyring(args.gpg_home, fingerprint, args.keyring_out)

    # Constant default, NOT derived from the output directory: the landing page is
    # compared byte-for-byte by the repo-determinism test, and two runs into
    # differently-named temp dirs must produce the same page.
    base_path = args.base_path or "hobbyos"
    write_index_page(args.repo_dir, components, architectures, stanzas, base_path)

    return {
        "debs": len(stanzas),
        "components": components,
        "architectures": architectures,
        "release_files": len(release_files),
        "fingerprint": fingerprint,
        "signed": not args.no_sign,
        "repo_dir": args.repo_dir,
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        prog="repo.py",
        description="Assemble and sign a HobbyOS Debian archive from .deb files",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog=(
            "examples:\n"
            "  python3 tools/pkg/repo.py --deb-dir obj/pkg --repo-dir obj/repo\n"
            "  python3 tools/pkg/repo.py --deb obj/pkg/*.deb --repo-dir obj/repo --no-sign\n"
            "  python3 tools/pkg/repo.py --deb-dir obj/pkg --repo-dir obj/repo --gen-key \\\n"
            "      --keyring-out tools/pkg/keys/hobbyos-archive.gpg\n"
        ),
    )
    parser.add_argument("--deb", action="append", default=[], metavar="FILE", help=".deb to publish (repeatable)")
    parser.add_argument("--deb-dir", action="append", default=[], metavar="DIR", help="directory of .debs (repeatable)")
    parser.add_argument("--repo-dir", required=True, help="output archive directory")
    parser.add_argument(
        "--base-path",
        default=None,
        help="URL path the archive is served under, for the landing page "
             "(default: hobbyos)",
    )
    parser.add_argument("--component", default="main", help="default component when no manifest says otherwise")
    parser.add_argument(
        "--component-for",
        action="append",
        metavar="NAME=COMP",
        help="force the component of one package (repeatable)",
    )
    parser.add_argument("--components", default="main hobbyos", help="components the archive may contain")
    parser.add_argument(
        "--manifests",
        action="append",
        metavar="DIR",
        help="manifest dir(s) used for name -> component (repeatable; default: tools/pkg/pkgs)",
    )
    parser.add_argument(
        "--architectures",
        default=" ".join(DEFAULT_ARCHITECTURES),
        help="space/comma separated architectures written to Release",
    )
    parser.add_argument(
        "--date",
        default=None,
        help="Release date (default: fixed 2026-01-01T00:00:00Z, or SOURCE_DATE_EPOCH; 'now' for real time)",
    )
    parser.add_argument(
        "--gpg-home",
        default=DEFAULT_GPG_HOME,
        help="GNUPGHOME holding the archive signing key (default: $HOBBYOS_GPGHOME or tools/pkg/keys/gnupg)",
    )
    parser.add_argument("--key-id", help="signing key id/fingerprint (default: first secret key)")
    parser.add_argument("--gen-key", action="store_true", help="create the archive key if none exists")
    parser.add_argument(
        "--keyring-out",
        help="export the public keyring (binary, apt Signed-By format) to this path",
    )
    parser.add_argument("--no-sign", action="store_true", help="skip signing (host tests only)")
    parser.add_argument("--no-clean", action="store_true", help="keep existing pool/ and dists/ content")
    parser.add_argument("--quiet", action="store_true", help="only print the summary line")
    args = parser.parse_args(argv)
    args.components = [c for c in args.components.replace(",", " ").split() if c]

    # Key bootstrap: `repo.py --gen-key --keyring-out ...` with no .deb inputs
    # creates the long-lived archive key and exports the public half, then exits.
    if not args.deb and not args.deb_dir and args.gen_key:
        try:
            require_tool("gpg")
            ensure_gpg_home(args.gpg_home)
            fingerprint = secret_key_fingerprint(args.gpg_home, args.key_id) or generate_key(args.gpg_home)
            print(f"repo: archive signing key {fingerprint}")
            if args.keyring_out:
                export_keyring(args.gpg_home, fingerprint, args.keyring_out)
                size, _md5, _sha1, sha256 = file_hashes(args.keyring_out)
                print(f"repo: public keyring {args.keyring_out} ({size} bytes, sha256 {sha256})")
            print(f"repo: GNUPGHOME {args.gpg_home} (keep private key material out of git and off the repo VM)")
        except PkgError as exc:
            print(f"repo.py: ERROR: {exc}", file=sys.stderr)
            return 2
        return 0

    try:
        summary = build_repo(args)
    except PkgError as exc:
        print(f"repo.py: ERROR: {exc}", file=sys.stderr)
        return 2

    signed = f"signed key {summary['fingerprint'][-16:]}" if summary["signed"] else "UNSIGNED"
    print(
        f"repo: {summary['debs']} package(s), components "
        f"[{' '.join(summary['components'])}], architectures "
        f"[{' '.join(summary['architectures'])}], {summary['release_files']} index file(s), "
        f"{signed} -> {summary['repo_dir']}"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
