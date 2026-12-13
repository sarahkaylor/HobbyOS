#!/usr/bin/env python3
"""verify.py - gate a HobbyOS Debian archive before it is published.

The gate fails (exit 1) on any of:

* a package referenced by ``Depends``/``Pre-Depends`` that neither exists in the
  generated indices, is not ``Provides``-satisfied, nor listed in the external
  allowlist (``tools/pkg/external-deps.txt``) -- i.e. an unresolvable dependency
  closure;
* an index hash/size in ``Release`` that does not match the file on disk, or an
  index file that ``Release`` does not cover;
* a bad or absent signature (clear-signed ``InRelease`` must match ``Release``
  byte for byte, ``Release.gpg`` must verify with ``gpgv --keyring``);
* a package whose ``Architecture`` is not listed in ``Release: Architectures``;
* a ``Filename`` in an index whose ``.deb`` is absent from the pool (or whose
  size/SHA256 disagree with the index);
* a package whose control lacks ``Description``, ``Installed-Size`` or
  ``Architecture``.

Exit codes: 0 = pass, 1 = gate failure, 2 = bad invocation.

Usage::

    python3 tools/pkg/verify.py --repo obj/repo \\
        --keyring tools/pkg/keys/hobbyos-archive.gpg
    python3 tools/pkg/verify.py --repo obj/repo --no-sign     # host tests only
"""

from __future__ import annotations

import argparse
import gzip
import lzma
import os
import re
import shutil
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from pkgcommon import (  # noqa: E402
    PkgError,
    file_hashes,
    parse_control,
    parse_stanzas,
    version_satisfies,
)

PKG_DIR = os.path.dirname(os.path.abspath(__file__))
REPO_ROOT = os.path.dirname(os.path.dirname(PKG_DIR))
DEFAULT_EXTERNAL_DEPS = os.path.join(PKG_DIR, "external-deps.txt")
DIST_NAME = "stable"

#: Packages that are legitimately provided outside this archive (Debian/Ubuntu
#: libraries per plan section 5, plus OS-image virtuals such as hobbyos-gui).
EXTERNAL_DEP_RE = re.compile(r"^[a-z0-9][a-z0-9+.-]*$")
DEP_ATOM_RE = re.compile(
    r"^(?P<name>[a-z0-9][a-z0-9+.-]*)"
    r"(?::(?P<multiarch>[a-z0-9-]+))?"
    r"\s*(?:\((?P<op>[<>=]+)\s*(?P<version>[^)\s]+)\s*\))?$"
)
ARCH_QUALIFIER_RE = re.compile(r"\[[^\]]*\]")
BUILD_PROFILE_RE = re.compile(r"<[^>]*>")


class VerifyError(PkgError):
    """The archive failed the gate."""


class Gate:
    """Collects pass/fail results so one run reports every problem it finds."""

    def __init__(self, quiet: bool = False) -> None:
        self.quiet = quiet
        self.checks = 0
        self.failures: list[str] = []

    def ok(self, name: str, detail: str = "") -> None:
        self.checks += 1
        if not self.quiet:
            suffix = f": {detail}" if detail else ""
            print(f"[ok] {name}{suffix}")

    def fail(self, name: str, detail: str) -> None:
        self.checks += 1
        self.failures.append(f"{name}: {detail}")
        print(f"[FAIL] {name}: {detail}")

    def check(self, name: str, condition: bool, detail: str = "", fail_detail: str = "") -> bool:
        if condition:
            self.ok(name, detail)
            return True
        self.fail(name, fail_detail or detail or "check failed")
        return False


# --------------------------------------------------------------------------------------
# Helpers
# --------------------------------------------------------------------------------------


def load_external_deps(path: str | None) -> set[str]:
    """Read the external dependency allowlist (one name per line, '#' comments)."""
    if not path or not os.path.exists(path):
        return set()
    names: set[str] = set()
    with open(path, encoding="utf-8") as f:
        for raw in f:
            line = raw.split("#", 1)[0].strip()
            if not line:
                continue
            match = re.match(r"^([a-z0-9][a-z0-9+.-]*)", line)
            if not match:
                raise VerifyError(f"{path}: bad external dependency line: {raw.strip()!r}")
            names.add(match.group(1))
    return names


def parse_release(text: str) -> tuple[dict[str, str], dict[str, list[tuple[str, int, str]]]]:
    """Parse Release into (header fields, {hash section: [(hash, size, path)]})."""
    fields: dict[str, str] = {}
    hashes: dict[str, list[tuple[str, int, str]]] = {}
    section: str | None = None
    for raw in text.splitlines():
        if not raw.strip():
            section = None
            continue
        if raw[0] in " \t":
            if section is None:
                raise VerifyError(f"Release: hash line outside a section: {raw!r}")
            parts = raw.split()
            if len(parts) != 3:
                raise VerifyError(f"Release: malformed hash line: {raw!r}")
            digest, size, path = parts
            try:
                hashes.setdefault(section, []).append((digest, int(size), path))
            except ValueError as exc:
                raise VerifyError(f"Release: bad size in {raw!r}") from exc
            continue
        key, sep, value = raw.partition(":")
        if not sep:
            raise VerifyError(f"Release: malformed line: {raw!r}")
        key = key.strip()
        value = value.strip()
        if key in ("MD5Sum", "SHA1", "SHA256", "SHA512") and not value:
            section = key
            hashes.setdefault(section, [])
            continue
        section = None
        fields[key] = value
    return fields, hashes


def clearsigned_payload(text: str) -> bytes | None:
    """Return the dash-unescaped payload of a clearsigned message (LF normalized)."""
    lines = text.splitlines(keepends=True)
    if not lines or not lines[0].startswith("-----BEGIN PGP SIGNED MESSAGE-----"):
        return None
    index = 1
    while index < len(lines) and lines[index].strip():
        index += 1
    index += 1  # blank line separating armor headers from the payload
    payload: list[str] = []
    while index < len(lines) and not lines[index].startswith("-----BEGIN PGP SIGNATURE-----"):
        line = lines[index]
        if line.startswith("- "):
            line = line[2:]
        payload.append(line)
        index += 1
    if index >= len(lines):
        return None
    return "".join(payload).replace("\r\n", "\n").encode()


def split_dep_field(value: str) -> list[list[tuple[str, str | None, str | None]]]:
    """Split a Depends-style field into clauses of (name, op, version) alternatives."""
    clauses: list[list[tuple[str, str | None, str | None]]] = []
    for clause in value.split(","):
        clause = ARCH_QUALIFIER_RE.sub("", BUILD_PROFILE_RE.sub("", clause)).strip()
        if not clause:
            continue
        alternatives: list[tuple[str, str | None, str | None]] = []
        for atom in clause.split("|"):
            atom = atom.strip()
            match = DEP_ATOM_RE.match(atom)
            if not match:
                raise VerifyError(f"cannot parse dependency atom {atom!r} in {value!r}")
            alternatives.append(
                (match.group("name"), match.group("op"), match.group("version"))
            )
        clauses.append(alternatives)
    return clauses


def gpgv_verify(keyring: str, *args: str) -> tuple[bool, str]:
    """Run gpgv against a keyring; return (ok, gpgv output)."""
    gpgv = shutil.which("gpgv")
    if not gpgv:
        return False, "gpgv not found in PATH (install gnupg; macOS: brew install gnupg)"
    proc = subprocess.run(
        [gpgv, "--keyring", keyring, *args], capture_output=True, text=True, check=False
    )
    output = (proc.stderr or proc.stdout).strip()
    return proc.returncode == 0, output


# --------------------------------------------------------------------------------------
# Gate
# --------------------------------------------------------------------------------------


def verify(repo_dir: str, keyring: str | None, no_sign: bool, external_deps: set[str],
           gate: Gate) -> dict:
    repo_dir = os.path.abspath(repo_dir)
    dist_dir = os.path.join(repo_dir, "dists", DIST_NAME)
    release_path = os.path.join(dist_dir, "Release")
    inrelease_path = os.path.join(dist_dir, "InRelease")
    release_gpg_path = os.path.join(dist_dir, "Release.gpg")

    # --- 1. layout -------------------------------------------------------------------
    if not gate.check(
        "layout",
        os.path.isdir(repo_dir) and os.path.isfile(release_path),
        f"{os.path.relpath(release_path, repo_dir)}",
        f"missing {os.path.relpath(release_path, repo_dir)} (not a Debian archive tree)",
    ):
        return {"packages": 0, "stanzas": 0}

    # --- 2. Release fields -----------------------------------------------------------
    with open(release_path, encoding="utf-8", errors="replace") as f:
        release_text = f.read()
    try:
        release, release_hashes = parse_release(release_text)
    except VerifyError as exc:
        gate.fail("release-fields", str(exc))
        return {"packages": 0, "stanzas": 0}

    required = ("Origin", "Label", "Suite", "Codename", "Date", "Architectures", "Components")
    missing = [field for field in required if not release.get(field)]
    if missing:
        gate.fail("release-fields", f"Release is missing field(s): {', '.join(missing)}")
    elif release["Origin"] != "HobbyOS" or release["Label"] != "HobbyOS":
        gate.fail(
            "release-fields",
            f"expected Origin/Label 'HobbyOS', got {release['Origin']!r}/{release['Label']!r}",
        )
    elif release["Suite"] != "stable" or release["Codename"] != "stable":
        gate.fail(
            "release-fields",
            f"expected Suite/Codename 'stable', got {release['Suite']!r}/{release['Codename']!r}",
        )
    else:
        gate.ok(
            "release-fields",
            f"Origin={release['Origin']} Suite={release['Suite']} "
            f"Architectures={release['Architectures']} Components={release['Components']}",
        )

    architectures = release.get("Architectures", "").split()
    components = release.get("Components", "").split()
    if not architectures:
        gate.fail("release-fields", "Release: Architectures is empty")
    if not components:
        gate.fail("release-fields", "Release: Components is empty")

    # --- 3. index hashes -------------------------------------------------------------
    sha256_entries = release_hashes.get("SHA256", [])
    if not sha256_entries:
        gate.fail("release-hashes", "Release has no SHA256 section")
    hash_ok = bool(sha256_entries)
    for digest, size, rel in sha256_entries:
        path = os.path.join(dist_dir, rel)
        if not os.path.isfile(path):
            gate.fail("release-hashes", f"{rel}: listed in Release but missing on disk")
            hash_ok = False
            continue
        actual_size, _md5, _sha1, actual_sha256 = file_hashes(path)
        if actual_size != size:
            gate.fail("release-hashes", f"{rel}: size {actual_size} != Release {size}")
            hash_ok = False
        elif actual_sha256 != digest:
            gate.fail(
                "release-hashes",
                f"{rel}: sha256 {actual_sha256[:16]}... != Release {digest[:16]}...",
            )
            hash_ok = False
    if hash_ok:
        gate.ok("release-hashes", f"{len(sha256_entries)} index file(s) match Release")

    # Every index file under dists/ must be covered by Release (no unhashed indexes).
    covered = {rel for _d, _s, rel in sha256_entries}
    uncovered: list[str] = []
    for dirpath, _dirnames, filenames in os.walk(dist_dir):
        for filename in sorted(filenames):
            rel = os.path.relpath(os.path.join(dirpath, filename), dist_dir).replace(os.sep, "/")
            if rel in ("Release", "InRelease", "Release.gpg"):
                continue
            if rel not in covered:
                uncovered.append(rel)
    if uncovered:
        gate.fail(
            "release-coverage",
            "index file(s) not covered by Release: " + ", ".join(sorted(uncovered)),
        )
    else:
        gate.ok("release-coverage", "all index files are hashed by Release")

    # --- 4. indices ------------------------------------------------------------------
    stanzas: list[dict[str, str]] = []
    seen_stanzas: dict[tuple[str, str, str], str] = {}
    index_ok = True
    gz_ok = True
    duplicate_problems: list[str] = []
    for component in components:
        for arch in architectures:
            binary_dir = os.path.join(dist_dir, component, f"binary-{arch}")
            packages_path = os.path.join(binary_dir, "Packages")
            rel = f"{component}/binary-{arch}/Packages"
            if not os.path.isfile(packages_path):
                gate.fail("index-parse", f"{rel}: missing")
                index_ok = False
                continue
            with open(packages_path, encoding="utf-8", errors="replace") as f:
                text = f.read()
            try:
                parsed = parse_stanzas(text)
            except PkgError as exc:
                gate.fail("index-parse", f"{rel}: {exc}")
                index_ok = False
                continue
            index_keys: set[tuple[str, str, str]] = set()
            for gz_name, decompressor in (
                ("Packages.gz", lambda b: gzip.decompress(b)),
                ("Packages.xz", lambda b: lzma.decompress(b)),
            ):
                variant = os.path.join(binary_dir, gz_name)
                if not os.path.isfile(variant):
                    gate.fail("index-parse", f"{component}/binary-{arch}/{gz_name}: missing")
                    gz_ok = False
                    continue
                try:
                    with open(variant, "rb") as f:
                        raw = decompressor(f.read())
                except (OSError, gzip.BadGzipFile, lzma.LZMAError) as exc:
                    gate.fail("index-parse", f"{component}/binary-{arch}/{gz_name}: {exc}")
                    gz_ok = False
                    continue
                if raw != text.encode("utf-8"):
                    gate.fail(
                        "index-parse",
                        f"{component}/binary-{arch}/{gz_name} does not match Packages",
                    )
                    gz_ok = False
            for stanza in parsed:
                key = (
                    stanza.get("Package", ""),
                    stanza.get("Version", ""),
                    stanza.get("Architecture", ""),
                )
                if key in index_keys:
                    duplicate_problems.append(f"{rel}: {key[0]} {key[1]} {key[2]}")
                    continue
                index_keys.add(key)
                if key in seen_stanzas:
                    continue
                seen_stanzas[key] = rel
                stanzas.append(stanza)
    if index_ok:
        gate.ok("index-parse", f"{len(stanzas)} package stanza(s) in {len(components) * len(architectures)} index file(s)")
    if gz_ok:
        gate.ok("index-compression", "Packages.gz / Packages.xz decompress to Packages")
    if duplicate_problems:
        gate.fail("index-duplicates", "duplicate stanza(s): " + ", ".join(sorted(set(duplicate_problems))))
    else:
        gate.ok("index-duplicates", f"{len(stanzas)} unique package/version/arch pair(s)")

    # --- 5. pool ---------------------------------------------------------------------
    pool_dir = os.path.join(repo_dir, "pool")
    if not os.path.isdir(pool_dir):
        gate.fail("pool", "pool/ directory is missing")
    pool_ok = True
    indexed_files: set[str] = set()
    for stanza in stanzas:
        name = stanza.get("Package", "<unnamed>")
        filename = stanza.get("Filename", "")
        version = stanza.get("Version", "")
        if not filename:
            gate.fail("pool", f"{name} {version}: stanza has no Filename field")
            pool_ok = False
            continue
        rel = os.path.normpath(filename).replace(os.sep, "/")
        if rel.startswith("../") or os.path.isabs(rel) or not rel.startswith("pool/"):
            gate.fail("pool", f"{name} {version}: Filename {filename!r} is not a pool/ path")
            pool_ok = False
            continue
        indexed_files.add(rel)
        path = os.path.join(repo_dir, rel)
        if not os.path.isfile(path):
            gate.fail("pool", f"{name} {version}: {filename} is absent from the pool")
            pool_ok = False
            continue
        actual_size, _md5, _sha1, actual_sha256 = file_hashes(path)
        index_size = stanza.get("Size", "")
        index_sha = stanza.get("SHA256", "")
        if index_size and (not index_size.isdigit() or int(index_size) != actual_size):
            gate.fail(
                "pool",
                f"{name} {version}: pool size {actual_size} != index Size {index_size!r}",
            )
            pool_ok = False
        if index_sha and index_sha != actual_sha256:
            gate.fail(
                "pool",
                f"{name} {version}: pool sha256 {actual_sha256[:16]}... != index "
                f"SHA256 {index_sha[:16]}...",
            )
            pool_ok = False
    if pool_ok:
        gate.ok("pool", f"{len(indexed_files)} package file(s) present and hash-matching")

    # Orphan pool files: a .deb in pool/ that no index mentions is a publishing bug.
    orphans = []
    for dirpath, _dirnames, filenames in os.walk(pool_dir):
        for filename in sorted(filenames):
            if not filename.endswith(".deb"):
                continue
            rel = os.path.relpath(os.path.join(dirpath, filename), repo_dir).replace(os.sep, "/")
            if rel not in indexed_files:
                orphans.append(rel)
    if orphans:
        gate.fail("pool-coverage", "pool file(s) not in any index: " + ", ".join(sorted(orphans)))
    else:
        gate.ok("pool-coverage", "every pool .deb is indexed")

    # --- 6. architecture coverage ----------------------------------------------------
    arch_bad = [
        f"{s.get('Package')} {s.get('Version')}: Architecture {s.get('Architecture')!r}"
        for s in stanzas
        if s.get("Architecture") not in architectures
    ]
    if arch_bad:
        gate.fail(
            "arch-coverage",
            f"architecture not in Release Architectures ({' '.join(architectures)}): "
            + "; ".join(arch_bad),
        )
    else:
        gate.ok("arch-coverage", f"every package arch is in {' '.join(architectures)}")

    # --- 7. control fields -----------------------------------------------------------
    control_bad: list[str] = []
    for stanza in stanzas:
        name = stanza.get("Package", "<unnamed>")
        version = stanza.get("Version", "?")
        for field in ("Description", "Installed-Size", "Architecture", "Package", "Version"):
            if not stanza.get(field):
                control_bad.append(f"{name} {version}: missing {field}")
        size = stanza.get("Installed-Size", "")
        if size and not size.isdigit():
            control_bad.append(f"{name} {version}: Installed-Size {size!r} is not a number")
        description = stanza.get("Description", "")
        if description and not description.split("\n")[0].strip():
            control_bad.append(f"{name} {version}: empty Description synopsis")
    if control_bad:
        gate.fail("control-fields", "; ".join(control_bad))
    else:
        gate.ok("control-fields", "every stanza has Description/Installed-Size/Architecture")

    # --- 8. dependency closure -------------------------------------------------------
    available: dict[str, list[str]] = {}
    provides: dict[str, list[str | None]] = {}
    for stanza in stanzas:
        name = stanza.get("Package", "")
        if name:
            available.setdefault(name, []).append(stanza.get("Version", "0"))
        for clause in split_dep_field(stanza.get("Provides", "")):
            for pname, pop, pversion in clause:
                provides.setdefault(pname, []).append(pversion)

    def satisfied(name: str, op: str | None, version: str | None) -> bool:
        if name in external_deps:
            return True
        for candidate in available.get(name, ()):
            if op is None or version_satisfies(candidate, op, version or ""):
                return True
        for provided in provides.get(name, ()):
            if op is None:
                return True
            if provided and version_satisfies(provided, op, version or ""):
                return True
        return False

    unresolved: list[str] = []
    for stanza in stanzas:
        name = stanza.get("Package", "<unnamed>")
        version = stanza.get("Version", "?")
        for field in ("Pre-Depends", "Depends"):
            value = stanza.get(field, "")
            if not value:
                continue
            for clause in split_dep_field(value):
                missing_alternatives = []
                for dep_name, op, dep_version in clause:
                    if not satisfied(dep_name, op, dep_version):
                        spec = dep_name
                        if op:
                            spec += f" ({op} {dep_version})"
                        missing_alternatives.append(spec)
                if len(missing_alternatives) == len(clause):
                    unresolved.append(f"{name} {version}: {field} {' | '.join(missing_alternatives)}")
    if unresolved:
        gate.fail("dep-closure", "; ".join(sorted(set(unresolved))))
    else:
        gate.ok(
            "dep-closure",
            f"{len(stanzas)} package(s) resolve against the indices"
            + (f" + {len(external_deps)} external name(s)" if external_deps else ""),
        )

    # --- 10. signatures --------------------------------------------------------------
    if no_sign:
        print("[skip] signature: --no-sign given (host tests only)")
    else:
        problems: list[str] = []
        if not os.path.isfile(inrelease_path):
            problems.append("InRelease is missing")
        if not os.path.isfile(release_gpg_path):
            problems.append("Release.gpg is missing")
        if problems:
            gate.fail("signature-present", "; ".join(problems))
        else:
            with open(inrelease_path, encoding="utf-8", errors="replace") as f:
                inrelease_text = f.read()
            payload = clearsigned_payload(inrelease_text)
            if payload is None:
                gate.fail("signature-present", "InRelease is not a clearsigned message")
            elif payload != release_text.encode("utf-8"):
                gate.fail(
                    "signature-present",
                    "InRelease payload does not match Release (stale or tampered metadata)",
                )
            elif os.path.getsize(release_gpg_path) == 0:
                gate.fail("signature-present", "Release.gpg is empty")
            else:
                gate.ok("signature-present", "InRelease clearsigns the current Release")

            if not keyring:
                gate.fail(
                    "signature-valid",
                    "no --keyring given, refusing to trust an unverified archive "
                    "(use --no-sign only for host tests)",
                )
            elif not os.path.isfile(keyring):
                gate.fail("signature-valid", f"keyring not found: {keyring}")
            else:
                ok_inrelease, out_inrelease = gpgv_verify(keyring, inrelease_path)
                ok_release, out_release = gpgv_verify(keyring, release_gpg_path, release_path)
                if ok_inrelease and ok_release:
                    gate.ok("signature-valid", f"gpgv accepts InRelease + Release.gpg ({os.path.basename(keyring)})")
                else:
                    detail = []
                    if not ok_inrelease:
                        last = out_inrelease.splitlines()[-1] if out_inrelease else "rejected"
                        detail.append(f"InRelease: gpgv rejected the signature ({last.removeprefix('gpgv: ')})")
                    if not ok_release:
                        last = out_release.splitlines()[-1] if out_release else "rejected"
                        detail.append(f"Release.gpg: gpgv rejected the signature ({last.removeprefix('gpgv: ')})")
                    gate.fail("signature-valid", "; ".join(detail))

    return {"packages": len({s.get("Package") for s in stanzas}), "stanzas": len(stanzas)}


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        prog="verify.py",
        description="Gate a HobbyOS Debian archive (layout, hashes, signature, deps, control)",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog=(
            "examples:\n"
            "  python3 tools/pkg/verify.py --repo obj/repo --keyring tools/pkg/keys/hobbyos-archive.gpg\n"
            "  python3 tools/pkg/verify.py --repo obj/repo --no-sign   # host tests only\n"
        ),
    )
    parser.add_argument("--repo", required=True, help="archive root (contains dists/ and pool/)")
    parser.add_argument("--keyring", help="public keyring for gpgv verification (binary or armored)")
    parser.add_argument("--no-sign", action="store_true", help="skip signature checks (host tests only)")
    parser.add_argument(
        "--external-deps",
        default=DEFAULT_EXTERNAL_DEPS,
        help="allowlist of dependency names satisfied outside this archive "
        "(default: tools/pkg/external-deps.txt)",
    )
    parser.add_argument("--no-external", action="store_true", help="do not load the external allowlist")
    parser.add_argument("--quiet", action="store_true", help="only print failures and the summary")
    args = parser.parse_args(argv)

    if not os.path.isdir(args.repo):
        print(f"verify.py: ERROR: --repo {args.repo!r} is not a directory", file=sys.stderr)
        return 2
    if args.no_sign and args.keyring:
        print("verify.py: ERROR: --no-sign and --keyring are mutually exclusive", file=sys.stderr)
        return 2

    try:
        external = set() if args.no_external else load_external_deps(args.external_deps)
    except PkgError as exc:
        print(f"verify.py: ERROR: {exc}", file=sys.stderr)
        return 2

    gate = Gate(quiet=args.quiet)
    try:
        stats = verify(args.repo, args.keyring, args.no_sign, external, gate)
    except PkgError as exc:
        gate.fail("internal", str(exc))
        stats = {"packages": 0, "stanzas": 0}

    if gate.failures:
        print(
            f"VERIFY: FAIL ({len(gate.failures)} error(s) in {gate.checks} check(s); "
            f"{stats['packages']} package(s), {stats['stanzas']} stanza(s))"
        )
        return 1
    print(
        f"VERIFY: PASS ({gate.checks} check(s); {stats['packages']} package(s), "
        f"{stats['stanzas']} stanza(s))"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
