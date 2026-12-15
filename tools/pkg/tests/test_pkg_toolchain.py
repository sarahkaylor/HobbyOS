#!/usr/bin/env python3
"""Host-side tests for the HobbyOS packaging toolchain.

No guest, no root, no network: everything is generated under ``obj/pkg-tests``
(gitignored). Runs with ``build.py``/``repo.py``/``verify.py`` on macOS
(dpkg-deb from Homebrew) and on Linux (dpkg + dpkg-deb).

Coverage:
  * build.py: manifest loading/validation, .deb format 2.0 + xz members,
    control fields, Installed-Size, payload paths/modes, reproducibility,
    --arch/--pkg selection, --allow-missing
  * repo.py: pool/dists layout, Release fields + hashes, determinism
  * verify.py: green archive, then one deliberate corruption per gate
    (hash, dependency closure, arch coverage, missing pool file, missing
    control field, absent signature, stale InRelease payload, orphan pool file)
  * signature path (gpg + gpgv): signed archive verifies, tampered signature
    and wrong keyring are rejected -- skipped when gpg/gpgv are absent

Usage:
    python3 tools/pkg/tests/test_pkg_toolchain.py [-v]
    tools/pkg/tests/run_all.sh
"""

from __future__ import annotations

import argparse
import hashlib
import os
import shutil
import subprocess
import sys
import tempfile
import tomllib

HERE = os.path.dirname(os.path.abspath(__file__))
PKG_DIR = os.path.dirname(HERE)
REPO_ROOT = os.path.dirname(os.path.dirname(PKG_DIR))
sys.path.insert(0, PKG_DIR)

from pkgcommon import (  # noqa: E402
    deb_control,
    deb_data_files,
    deb_installed_size_kib,
    file_hashes,
    repo_path_for,
)

PYTHON = sys.executable or "python3"
BUILD_PY = os.path.join(PKG_DIR, "build.py")
REPO_PY = os.path.join(PKG_DIR, "repo.py")
VERIFY_PY = os.path.join(PKG_DIR, "verify.py")
MANIFESTS = os.path.join(PKG_DIR, "pkgs")
# Work dir: obj/pkg-tests inside a real checkout, a temp dir when tools/pkg was
# copied out of the tree (e.g. the linuxci harness rsyncs only tools/pkg).
if os.environ.get("HOBBYOS_PKG_TEST_WORK"):
    WORK = os.environ["HOBBYOS_PKG_TEST_WORK"]
elif os.path.exists(os.path.join(REPO_ROOT, ".git")):
    WORK = os.path.join(REPO_ROOT, "obj", "pkg-tests")
else:
    # Prefer /tmp: macOS's TMPDIR (/var/folders/...) plus GNUPGHOME/S.gpg-agent
    # can exceed the 104-byte unix socket limit gpg-agent needs.
    _tmp = "/tmp" if os.path.isdir("/tmp") else None
    WORK = os.path.join(tempfile.mkdtemp(prefix="hobbyos-pkg-tests-", dir=_tmp), "work")
FIXTURES = os.path.join(WORK, "fixtures")
OUT = os.path.join(WORK, "out")
OUT2 = os.path.join(WORK, "out2")
ARCHIVE = os.path.join(WORK, "repo")
ARCHIVE2 = os.path.join(WORK, "repo2")

VERBOSE = False


# --------------------------------------------------------------------------------------
# Harness
# --------------------------------------------------------------------------------------


class Harness:
    def __init__(self) -> None:
        self.total = 0
        self.passed = 0
        self.failed = 0
        self.failures: list[tuple[str, str]] = []
        self.skipped: list[tuple[str, str]] = []

    def _label(self, name: str) -> str:
        return f"{self.total:2d} - {name}"

    def ok(self, name: str) -> None:
        self.total += 1
        self.passed += 1
        print(f"ok   {self._label(name)}")

    def fail(self, name: str, detail: str) -> None:
        self.total += 1
        self.failed += 1
        self.failures.append((name, detail))
        print(f"FAIL {self._label(name)}")
        for line in str(detail).strip().splitlines():
            print(f"       {line}")

    def check(self, name: str, condition: bool, detail: str = "") -> bool:
        if condition:
            self.ok(name)
        else:
            self.fail(name, detail or "assertion failed")
        return condition

    def check_equal(self, name: str, actual, expected) -> bool:
        if actual == expected:
            self.ok(name)
            return True
        self.fail(name, f"expected: {expected!r}\nactual:   {actual!r}")
        return False

    def skip(self, name: str, reason: str) -> None:
        self.skipped.append((name, reason))
        print(f"skip {self._label(name)}: {reason}")


def run(cmd: list[str], cwd: str | None = None) -> subprocess.CompletedProcess:
    if VERBOSE:
        print("+", " ".join(cmd))
    return subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, check=False)


def tail(text: str, limit: int = 12) -> str:
    lines = [line for line in text.strip().splitlines() if line.strip()]
    return "\n".join(lines[-limit:])


def require_ok(harness: Harness, name: str, proc: subprocess.CompletedProcess) -> bool:
    return harness.check(
        name,
        proc.returncode == 0,
        f"exit {proc.returncode}\nstdout:\n{tail(proc.stdout)}\nstderr:\n{tail(proc.stderr)}",
    )


def require_fail(harness: Harness, name: str, proc: subprocess.CompletedProcess, needle: str) -> bool:
    combined = (proc.stdout or "") + (proc.stderr or "")
    ok = proc.returncode != 0 and needle in combined
    return harness.check(
        name,
        ok,
        f"expected non-zero exit containing {needle!r}\n"
        f"exit {proc.returncode}\nstdout:\n{tail(proc.stdout)}\nstderr:\n{tail(proc.stderr)}",
    )


# --------------------------------------------------------------------------------------
# Fixtures
# --------------------------------------------------------------------------------------

sys.path.insert(0, HERE)
from pkg_fixtures import (  # noqa: E402
    fixture_path,
    load_raw_manifests as load_manifests,
    make_fixtures,
)


def make_tree_fixtures(manifests: list[dict], fixtures_root: str) -> None:
    """Synthesize deterministic trees for ``tree_src`` entries.

    ``pkg_fixtures.make_fixtures`` covers ``src`` entries only; tree entries need
    nested directories, preserved file modes (0644/0600/0755) and a symlink so
    the tree-staging path is exercised by the regular build-all test.
    """
    for index, manifest in enumerate(manifests):
        for entry in manifest["files"]:
            tree = entry.get("tree_src")
            if not tree:
                continue
            arches = ["arm64", "amd64"] if "$OBJ_DIR" in tree else ["shared"]
            for arch in arches:
                root = fixture_path(tree, arch, fixtures_root)
                os.makedirs(os.path.join(root, "nested"), exist_ok=True)
                for rel, mode in (("entry.txt", 0o644), ("nested/data.bin", 0o600),
                                  ("nested/run.sh", 0o755)):
                    path = os.path.join(root, *rel.split("/"))
                    os.makedirs(os.path.dirname(path), exist_ok=True)
                    body = (
                        f"HBYOS-TEST-TREE\npackage={manifest['name']}\n"
                        f"dest={entry['dest']}\narch={arch}\nrel={rel}\nindex={index}\n"
                    ).encode()
                    with open(path, "wb") as f:
                        f.write(body)
                    os.chmod(path, mode)
                link = os.path.join(root, "nested", "link.txt")
                if not os.path.lexists(link):
                    os.symlink("data.bin", link)


def selected_units(manifests: list[dict], arches: list[str]) -> list[tuple[str, str]]:
    units = []
    for manifest in manifests:
        raw = manifest["arch"]
        declared = [raw] if isinstance(raw, str) else list(raw)
        for arch in declared:
            if arch == "all":
                if "all" in arches:
                    units.append((manifest["name"], arch))
            elif arch in arches:
                units.append((manifest["name"], arch))
    return sorted(units)


def build_cmd(*extra: str) -> list[str]:
    return [
        PYTHON,
        BUILD_PY,
        "--repo-root",
        FIXTURES,
        "--keys-dir",
        os.path.join(FIXTURES, "keys"),
        "--out-dir",
        OUT,
        *extra,
    ]


# --------------------------------------------------------------------------------------
# Small helpers
# --------------------------------------------------------------------------------------


def ar_members(path: str) -> list[tuple[str, int, int]]:
    """Return ``(name, offset, size)`` for each member of an ar archive."""
    members: list[tuple[str, int, int]] = []
    with open(path, "rb") as f:
        if f.read(8) != b"!<arch>\n":
            raise AssertionError(f"{path}: not an ar archive")
        while True:
            header = f.read(60)
            if len(header) < 60:
                break
            name = header[0:16].decode("ascii").strip().rstrip("/")
            size_field = header[48:58].decode("ascii").strip()
            if not size_field.isdigit():
                raise AssertionError(f"{path}: bad ar header size {size_field!r}")
            size = int(size_field)
            offset = f.tell()
            members.append((name, offset, size))
            f.seek(size + (size % 2), os.SEEK_CUR)
    return members


def ar_member_bytes(path: str, name: str) -> bytes:
    for member_name, offset, size in ar_members(path):
        if member_name == name:
            with open(path, "rb") as f:
                f.seek(offset)
                return f.read(size)
    raise AssertionError(f"{path}: no member {name!r}")


def tree_hashes(root: str) -> dict[str, str]:
    result: dict[str, str] = {}
    for dirpath, _dirnames, filenames in os.walk(root):
        for filename in filenames:
            path = os.path.join(dirpath, filename)
            rel = os.path.relpath(path, root).replace(os.sep, "/")
            result[rel] = file_hashes(path)[3]
    return result


def refresh_release(repo_dir: str) -> None:
    """Recompute Release hash sections (used to craft a targeted corrupt archive)."""
    dist = os.path.join(repo_dir, "dists", "stable")
    release_path = os.path.join(dist, "Release")
    with open(release_path, encoding="utf-8") as f:
        text = f.read()
    headers = text.split("MD5Sum:", 1)[0].rstrip("\n") + "\n"
    files = []
    for dirpath, _dirnames, filenames in os.walk(dist):
        for filename in filenames:
            rel = os.path.relpath(os.path.join(dirpath, filename), dist).replace(os.sep, "/")
            if rel in ("Release", "InRelease", "Release.gpg"):
                continue
            files.append(rel)
    md5_lines, sha1_lines, sha256_lines = [], [], []
    for rel in sorted(files):
        size, md5, sha1, sha256 = file_hashes(os.path.join(dist, rel))
        md5_lines.append(f" {md5} {size:16d} {rel}")
        sha1_lines.append(f" {sha1} {size:16d} {rel}")
        sha256_lines.append(f" {sha256} {size:16d} {rel}")
    with open(release_path, "w", encoding="utf-8") as f:
        f.write(
            headers
            + "MD5Sum:\n" + "\n".join(md5_lines) + "\n"
            + "SHA1:\n" + "\n".join(sha1_lines) + "\n"
            + "SHA256:\n" + "\n".join(sha256_lines) + "\n"
        )
    for stale in ("InRelease", "Release.gpg"):
        path = os.path.join(dist, stale)
        if os.path.exists(path):
            os.unlink(path)


def repack_without_field(deb_path: str, out_path: str, field: str) -> None:
    """Rebuild a .deb with one control field removed (deliberate corruption)."""
    staging = os.path.join(WORK, "repack")
    shutil.rmtree(staging, ignore_errors=True)
    proc = run(["dpkg-deb", "-R", deb_path, staging])
    if proc.returncode != 0:
        raise AssertionError(f"dpkg-deb -R failed: {proc.stderr}")
    control_path = os.path.join(staging, "DEBIAN", "control")
    with open(control_path, encoding="utf-8") as f:
        lines = f.read().splitlines()
    kept = [line for line in lines if not line.startswith(field + ":")]
    with open(control_path, "w", encoding="utf-8") as f:
        f.write("\n".join(kept) + "\n")
    proc = run(
        ["dpkg-deb", "--root-owner-group", "-Zxz", "-b", staging, out_path]
    )
    if proc.returncode != 0:
        raise AssertionError(f"dpkg-deb -b failed: {proc.stderr}")


# --------------------------------------------------------------------------------------
# Tests: build.py
# --------------------------------------------------------------------------------------


def test_build(harness: Harness, manifests: list[dict]) -> None:
    expected_units = selected_units(manifests, ["arm64", "amd64", "all"])
    expected_names = sorted(f"{name}_{next(m['version'] for m in manifests if m['name'] == name)}_{arch}.deb"
                            for name, arch in expected_units)

    shutil.rmtree(OUT, ignore_errors=True)
    proc = run(build_cmd("--arch", "both", "--arch", "all"))
    if not require_ok(harness, "build-all: build.py --arch both --arch all", proc):
        return
    produced = sorted(name for name in os.listdir(OUT) if name.endswith(".deb"))
    harness.check_equal("build-all: one .deb per (package, arch)", produced, expected_names)
    harness.check(
        "build-all: summary counts every package",
        f"{len(expected_names)} package(s) written" in proc.stdout,
        proc.stdout,
    )

    # --- .deb container format -------------------------------------------------------
    bad_format = []
    for name in produced:
        path = os.path.join(OUT, name)
        members = ar_members(path)
        if [m[0] for m in members] != ["debian-binary", "control.tar.xz", "data.tar.xz"]:
            bad_format.append(f"{name}: members {[m[0] for m in members]}")
            continue
        if ar_member_bytes(path, "debian-binary") != b"2.0\n":
            bad_format.append(f"{name}: debian-binary is not 2.0")
    harness.check(
        "build-deb-format: ar members debian-binary/control.tar.xz/data.tar.xz, format 2.0",
        not bad_format,
        "\n".join(bad_format),
    )

    # --- control fields --------------------------------------------------------------
    problems = []
    for manifest in manifests:
        raw = manifest["arch"]
        declared = [raw] if isinstance(raw, str) else list(raw)
        for arch in declared:
            if arch not in ("arm64", "amd64", "all"):
                continue
            if (manifest["name"], arch) not in expected_units:
                continue
            name = f"{manifest['name']}_{manifest['version']}_{arch}.deb"
            control = deb_control(os.path.join(OUT, name))
            for field in ("Package", "Version", "Architecture", "Maintainer",
                          "Section", "Priority", "Installed-Size", "Description"):
                if not control.get(field):
                    problems.append(f"{name}: missing {field}")
            if control.get("Package") != manifest["name"]:
                problems.append(f"{name}: Package {control.get('Package')!r}")
            if control.get("Architecture") != arch:
                problems.append(f"{name}: Architecture {control.get('Architecture')!r} != {arch}")
            if control.get("Section") != manifest["section"]:
                problems.append(f"{name}: Section {control.get('Section')!r}")
            if control.get("Priority") != manifest.get("priority", "optional"):
                problems.append(f"{name}: Priority {control.get('Priority')!r}")
            if "<" not in control.get("Maintainer", ""):
                problems.append(f"{name}: Maintainer {control.get('Maintainer')!r}")
            if "\n" not in control.get("Description", ""):
                problems.append(f"{name}: Description is not multi-line")
            if not control.get("Installed-Size", "").isdigit():
                problems.append(f"{name}: Installed-Size {control.get('Installed-Size')!r}")
    harness.check(
        "build-control: Package/Version/Architecture/Maintainer/Section/Priority/"
        "Installed-Size + multi-line Description",
        not problems,
        "\n".join(problems),
    )

    # --- Declared metadata matches the manifests -------------------------------------
    problems = []
    for manifest in manifests:
        for arch in ("arm64", "amd64", "all"):
            if (manifest["name"], arch) not in expected_units:
                continue
            control = deb_control(os.path.join(OUT, f"{manifest['name']}_{manifest['version']}_{arch}.deb"))
            expected_depends = ", ".join(manifest.get("depends", []))
            if control.get("Depends", "") != expected_depends:
                problems.append(
                    f"{manifest['name']} [{arch}]: Depends {control.get('Depends')!r} != {expected_depends!r}"
                )
            expected_provides = ", ".join(manifest.get("provides", []))
            if control.get("Provides", "") != expected_provides:
                problems.append(
                    f"{manifest['name']} [{arch}]: Provides {control.get('Provides')!r} != {expected_provides!r}"
                )
    harness.check("build-control: Depends/Provides match the manifests", not problems, "\n".join(problems))

    # --- Installed-Size is the staged-byte computation -------------------------------
    problems = []
    for name in produced:
        control = deb_control(os.path.join(OUT, name))
        computed = deb_installed_size_kib(deb_data_files(os.path.join(OUT, name)))
        if int(control["Installed-Size"]) != computed:
            problems.append(f"{name}: Installed-Size {control['Installed-Size']} != computed {computed}")
    harness.check(
        "build-installed-size: Installed-Size == sum(ceil(file size / 1024))",
        not problems,
        "\n".join(problems),
    )

    # --- Payload paths, ownership and modes ------------------------------------------
    games = os.path.join(OUT, "hobbyos-games_1.0.0-1_arm64.deb")
    proc = run(["dpkg-deb", "-c", games])
    listing = proc.stdout
    checks = {
        "./PONG.BIN": "-rwxr-xr-x root/root",
        "./STARDUST.BIN": "-rwxr-xr-x root/root",
        "./XNIBBLER.BIN": "-rwxr-xr-x root/root",
        "./GAMES/XNIBBLER.BIN": "-rwxr-xr-x root/root",
    }
    problems = [f"{path} missing from dpkg-deb -c" for path in checks if path not in listing]
    problems += [f"{path} not {mode}" for path, mode in checks.items()
                 if path in listing and mode not in [ln for ln in listing.splitlines() if ln.endswith(path)][0]]
    base_listing = run(["dpkg-deb", "-c", os.path.join(OUT, "hobbyos-base_1.0.0-1_all.deb")]).stdout
    if "./etc/hobbyos-release" not in base_listing:
        problems.append("./etc/hobbyos-release missing from hobbyos-base")
    xcompat_listing = run(["dpkg-deb", "-c", os.path.join(OUT, "hobbyos-xcompat_1.0.0-1_amd64.deb")]).stdout
    if "./usr/lib/x86_64-linux-gnu/libX11.so.6" not in xcompat_listing:
        problems.append("libX11.so.6 missing from hobbyos-xcompat")
    harness.check("build-payloads: /, /GAMES and multiarch paths, root:root 0755", not problems,
                  "\n".join(problems))

    # --- Reproducibility -------------------------------------------------------------
    shutil.rmtree(OUT2, ignore_errors=True)
    proc = run(build_cmd("--arch", "both", "--arch", "all", "--out-dir", OUT2))
    if require_ok(harness, "build-determinism: second build succeeds", proc):
        first = tree_hashes(OUT)
        second = tree_hashes(OUT2)
        differing = sorted(k for k in first if first.get(k) != second.get(k))
        harness.check_equal("build-determinism: identical .deb bytes across two builds", differing, [])

    # --- Selection -------------------------------------------------------------------
    shutil.rmtree(os.path.join(WORK, "sel-all"), ignore_errors=True)
    proc = run(build_cmd("--arch", "all", "--out-dir", os.path.join(WORK, "sel-all")))
    produced_all = sorted(os.listdir(os.path.join(WORK, "sel-all")))
    expected_all = sorted(n for n in expected_names if n.endswith("_all.deb"))
    harness.check(
        "build-selection: --arch all builds only Architecture: all packages",
        proc.returncode == 0 and produced_all == expected_all,
        f"exit {proc.returncode}\nproduced: {produced_all}\nexpected: {expected_all}\n{tail(proc.stderr)}",
    )
    shutil.rmtree(os.path.join(WORK, "sel-one"), ignore_errors=True)
    proc = run(build_cmd("--arch", "arm64", "--pkg", "hobbyos-games",
                         "--out-dir", os.path.join(WORK, "sel-one")))
    produced_one = sorted(os.listdir(os.path.join(WORK, "sel-one")))
    harness.check_equal("build-selection: --pkg builds exactly one package",
                        (proc.returncode, produced_one),
                        (0, ["hobbyos-games_1.0.0-1_arm64.deb"]))

    # --- Missing payloads ------------------------------------------------------------
    empty = os.path.join(WORK, "empty-build-dir")
    os.makedirs(empty, exist_ok=True)
    proc = run(build_cmd("--arch", "arm64", "--build-dir", empty,
                         "--out-dir", os.path.join(WORK, "missing")))
    harness.check(
        "build-missing: missing payloads fail without --allow-missing",
        proc.returncode != 0 and "missing payload files" in (proc.stderr + proc.stdout),
        f"exit {proc.returncode}\nstderr:\n{tail(proc.stderr)}",
    )
    proc = run(build_cmd("--arch", "arm64", "--build-dir", empty, "--allow-missing",
                         "--out-dir", os.path.join(WORK, "missing")))
    produced_missing = sorted(os.listdir(os.path.join(WORK, "missing")))
    harness.check(
        "build-missing: --allow-missing skips with WARNING and still builds arch:all",
        proc.returncode == 0
        and "WARNING: skipping" in proc.stderr
        and produced_missing == sorted(
            n for n in expected_names
            if n.endswith("_all.deb") and not n.startswith("freedoom-wad_")
        ),
        f"exit {proc.returncode}\nstderr:\n{tail(proc.stderr)}\nproduced: {produced_missing}",
    )

    # --- Manifest validation ---------------------------------------------------------
    bad_dir = os.path.join(WORK, "bad-manifests")
    shutil.rmtree(bad_dir, ignore_errors=True)
    os.makedirs(bad_dir)
    with open(os.path.join(bad_dir, "typo.toml"), "w", encoding="utf-8") as f:
        f.write('name = "hobbyos-typo"\nversion = "1.0.0-1"\narch = "all"\n'
                'descripton = "typo"\nfiles = [{ dest = "/x", text = "x" }]\n')
    proc = run(build_cmd("--manifests", bad_dir, "--arch", "all",
                         "--out-dir", os.path.join(WORK, "bad-out")))
    harness.check(
        "manifest-strict: unknown key is rejected",
        proc.returncode == 2 and "unknown manifest key" in (proc.stderr + proc.stdout),
        f"exit {proc.returncode}\nstderr:\n{tail(proc.stderr)}",
    )

    with open(os.path.join(bad_dir, "typo.toml"), "w", encoding="utf-8") as f:
        f.write('name = "hobbyos-escape"\nversion = "1.0.0-1"\narch = "all"\n'
                'description = "escape attempt"\nfiles = [{ dest = "/../escape", text = "x" }]\n')
    proc = run(build_cmd("--manifests", bad_dir, "--arch", "all",
                         "--out-dir", os.path.join(WORK, "bad-out")))
    harness.check(
        "manifest-strict: dest escaping the staging root is rejected",
        proc.returncode == 2 and "must be normalized" in (proc.stderr + proc.stdout),
        f"exit {proc.returncode}\nstderr:\n{tail(proc.stderr)}",
    )

    # --- Per-file arch selector -------------------------------------------------------
    arch_dir = os.path.join(WORK, "arch-manifests")
    shutil.rmtree(arch_dir, ignore_errors=True)
    os.makedirs(arch_dir)
    with open(os.path.join(arch_dir, "archsel.toml"), "w", encoding="utf-8") as f:
        f.write(
            'name = "hobbyos-archsel"\nversion = "1.0.0-1"\n'
            'arch = ["arm64", "amd64"]\n'
            'description = """Per-file arch selection test\n'
            ' Uses one dest for arm64 and amd64 payloads.\n"""\n'
            'files = [\n'
            '  { dest = "/KERNEL.BIN", mode = "0755", text = "arm-kernel\\n", arch = "arm64" },\n'
            '  { dest = "/KERNEL.BIN", mode = "0755", text = "amd-kernel\\n", arch = "amd64" },\n'
            '  { dest = "/COMMON.TXT", text = "common\\n" },\n'
            ']\n'
        )
    arm_out = os.path.join(WORK, "arch-out")
    shutil.rmtree(arm_out, ignore_errors=True)
    contents = {}
    problems = []
    for arch in ("arm64", "amd64"):
        proc = run(build_cmd("--manifests", arch_dir, "--arch", arch, "--out-dir", arm_out))
        if proc.returncode != 0:
            problems.append(f"{arch}: build failed: {tail(proc.stderr)}")
            continue
        deb = os.path.join(arm_out, f"hobbyos-archsel_1.0.0-1_{arch}.deb")
        listing = run(["dpkg-deb", "-c", deb]).stdout
        if "./KERNEL.BIN" not in listing or "./COMMON.TXT" not in listing:
            problems.append(f"{arch}: payload paths missing in dpkg-deb -c")
        extract = os.path.join(WORK, f"arch-extract-{arch}")
        shutil.rmtree(extract, ignore_errors=True)
        run(["dpkg-deb", "-x", deb, extract])
        try:
            contents[arch] = open(os.path.join(extract, "KERNEL.BIN"), encoding="utf-8").read()
        except OSError as exc:
            problems.append(f"{arch}: extract failed: {exc}")
    if contents.get("arm64") != "arm-kernel\n":
        problems.append(f"arm64 KERNEL.BIN = {contents.get('arm64')!r}")
    if contents.get("amd64") != "amd-kernel\n":
        problems.append(f"amd64 KERNEL.BIN = {contents.get('amd64')!r}")
    harness.check(
        "build-file-arch: per-file arch selector ships the matching payload (same dest per arch)",
        not problems,
        "\n".join(problems),
    )

    with open(os.path.join(arch_dir, "archsel.toml"), "w", encoding="utf-8") as f:
        f.write(
            'name = "hobbyos-badarch"\nversion = "1.0.0-1"\narch = "all"\n'
            'description = """Bad file arch\n\n"""\n'
            'files = [{ dest = "/x", text = "x", arch = "riscv64" }]\n'
        )
    proc = run(build_cmd("--manifests", arch_dir, "--arch", "all",
                         "--out-dir", os.path.join(WORK, "bad-out")))
    harness.check(
        "manifest-strict: invalid per-file arch is rejected",
        proc.returncode == 2 and "invalid arch" in (proc.stderr + proc.stdout),
        f"exit {proc.returncode}\nstderr:\n{tail(proc.stderr)}",
    )

    # --- tree_src directory entries ---------------------------------------------------
    tree_src = os.path.join(FIXTURES, "obj", "all", "tree-src")
    shutil.rmtree(tree_src, ignore_errors=True)
    os.makedirs(os.path.join(tree_src, "nested"))
    with open(os.path.join(tree_src, "entry.txt"), "wb") as f:
        f.write(b"tree entry\n")
    os.chmod(os.path.join(tree_src, "entry.txt"), 0o644)
    with open(os.path.join(tree_src, "nested", "data.bin"), "wb") as f:
        f.write(b"nested data\n")
    os.chmod(os.path.join(tree_src, "nested", "data.bin"), 0o600)
    with open(os.path.join(tree_src, "nested", "run.sh"), "wb") as f:
        f.write(b"#!/bin/sh\n")
    os.chmod(os.path.join(tree_src, "nested", "run.sh"), 0o755)
    os.symlink("data.bin", os.path.join(tree_src, "nested", "link.txt"))

    tree_dir = os.path.join(WORK, "tree-manifests")
    shutil.rmtree(tree_dir, ignore_errors=True)
    os.makedirs(tree_dir)
    with open(os.path.join(tree_dir, "treetest.toml"), "w", encoding="utf-8") as f:
        f.write(
            'name = "hobbyos-treetest"\nversion = "1.0.0-1"\narch = "all"\n'
            'description = """Directory tree staging test\n'
            ' Ships $OBJ_DIR/tree-src at /TREE.\n"""\n'
            'files = [{ tree_src = "$OBJ_DIR/tree-src", dest = "/TREE" }]\n'
        )
    tree_out = os.path.join(WORK, "tree-out")
    shutil.rmtree(tree_out, ignore_errors=True)
    proc = run(build_cmd("--manifests", tree_dir, "--arch", "all", "--out-dir", tree_out))
    problems = []
    if proc.returncode != 0:
        problems.append(f"build failed: {tail(proc.stderr)}")
    else:
        deb = os.path.join(tree_out, "hobbyos-treetest_1.0.0-1_all.deb")
        listing = run(["dpkg-deb", "-c", deb]).stdout
        if "./TREE/nested/run.sh" not in listing:
            problems.append("nested/run.sh missing from dpkg-deb -c")
        run_sh_line = next((ln for ln in listing.splitlines() if ln.endswith("./TREE/nested/run.sh")), "")
        data_line = next((ln for ln in listing.splitlines() if ln.endswith("./TREE/nested/data.bin")), "")
        link_line = next((ln for ln in listing.splitlines() if "./TREE/nested/link.txt" in ln), "")
        if "-rwxr-xr-x" not in run_sh_line:
            problems.append(f"run.sh mode not preserved 0755: {run_sh_line!r}")
        if "-rw-------" not in data_line:
            problems.append(f"data.bin mode not preserved 0600: {data_line!r}")
        if "-> data.bin" not in link_line:
            problems.append(f"symlink missing or wrong target: {link_line!r}")
        extract = os.path.join(WORK, "tree-extract")
        shutil.rmtree(extract, ignore_errors=True)
        run(["dpkg-deb", "-x", deb, extract])
        if not os.path.isfile(os.path.join(extract, "TREE", "nested", "run.sh")):
            problems.append("extracted run.sh missing")
        if open(os.path.join(extract, "TREE", "entry.txt"), "rb").read() != b"tree entry\n":
            problems.append("entry.txt content mismatch")
        link_path = os.path.join(extract, "TREE", "nested", "link.txt")
        if not os.path.islink(link_path) or os.readlink(link_path) != "data.bin":
            problems.append("extracted link.txt is not a symlink to data.bin")
    harness.check(
        "build-tree: tree_src stages nested files, dirs, symlinks and preserves modes",
        not problems,
        "\n".join(problems),
    )

    with open(os.path.join(tree_dir, "treetest.toml"), "w", encoding="utf-8") as f:
        f.write(
            'name = "hobbyos-treetest"\nversion = "1.0.0-1"\narch = "all"\n'
            'description = """Missing tree source\n"""\n'
            'files = [{ tree_src = "$OBJ_DIR/no-such-tree", dest = "/TREE" }]\n'
        )
    proc = run(build_cmd("--manifests", tree_dir, "--arch", "all",
                         "--out-dir", os.path.join(WORK, "tree-missing")))
    harness.check(
        "build-tree: missing tree_src is reported as missing payload",
        proc.returncode == 2 and "missing payload files" in (proc.stderr + proc.stdout)
        and "no-such-tree" in (proc.stderr + proc.stdout),
        f"exit {proc.returncode}\nstderr:\n{tail(proc.stderr)}",
    )


# --------------------------------------------------------------------------------------
# Tests: repo.py + verify.py
# --------------------------------------------------------------------------------------


def test_repo_and_verify(harness: Harness) -> None:
    shutil.rmtree(ARCHIVE, ignore_errors=True)
    proc = run([PYTHON, REPO_PY, "--deb-dir", OUT, "--repo-dir", ARCHIVE, "--no-sign"])
    if not require_ok(harness, "repo-generate: repo.py --no-sign", proc):
        return

    dist = os.path.join(ARCHIVE, "dists", "stable")
    release = open(os.path.join(dist, "Release"), encoding="utf-8").read()
    problems = []
    for field, expected in (
        ("Origin", "HobbyOS"),
        ("Label", "HobbyOS"),
        ("Suite", "stable"),
        ("Codename", "stable"),
        ("Architectures", "amd64 arm64 all"),
        ("Components", "main hobbyos"),
    ):
        if f"{field}: {expected}" not in release:
            problems.append(f"Release missing {field}: {expected}")
    if "SHA256:" not in release or "MD5Sum:" not in release:
        problems.append("Release has no hash sections")
    harness.check("repo-release: Origin/Label/Suite/Codename/Architectures/Components + SHA256",
                  not problems, "\n".join(problems))

    expected_layout = [
        "dists/stable/main/binary-amd64/Packages",
        "dists/stable/main/binary-arm64/Packages",
        "dists/stable/main/binary-all/Packages",
        "dists/stable/hobbyos/binary-amd64/Packages",
        "dists/stable/main/binary-arm64/Packages.gz",
        "dists/stable/main/binary-arm64/Packages.xz",
        "pool/main/h/hobbyos-base/hobbyos-base_1.0.0-1_all.deb",
        "pool/hobbyos/h/hobbyos-browser/hobbyos-browser_1.0.0-1_arm64.deb",
        "pool/main/d/doom/doom_1.0.0-1_amd64.deb",
    ]
    missing = [rel for rel in expected_layout if not os.path.exists(os.path.join(ARCHIVE, rel))]
    harness.check("repo-layout: pool/<component>/<prefix>/<name>/ + dists/stable/<component>/binary-<arch>/",
                  not missing, "missing: " + ", ".join(missing))

    packages_main_arm64 = open(os.path.join(dist, "main", "binary-arm64", "Packages"),
                               encoding="utf-8").read()
    harness.check(
        "repo-index: Arch: all packages are listed in every binary-<arch> index",
        "Package: hobbyos-base\n" in packages_main_arm64
        and "Filename: pool/main/h/hobbyos-base/hobbyos-base_1.0.0-1_all.deb" in packages_main_arm64,
        packages_main_arm64[:400],
    )

    # --- Determinism -----------------------------------------------------------------
    shutil.rmtree(ARCHIVE2, ignore_errors=True)
    proc = run([PYTHON, REPO_PY, "--deb-dir", OUT, "--repo-dir", ARCHIVE2, "--no-sign"])
    if require_ok(harness, "repo-determinism: second generation succeeds", proc):
        first = tree_hashes(ARCHIVE)
        second = tree_hashes(ARCHIVE2)
        differing = sorted(k for k in first if first.get(k) != second.get(k))
        harness.check_equal("repo-determinism: identical index bytes across two runs", differing, [])

    # --- Green gate ------------------------------------------------------------------
    proc = run([PYTHON, VERIFY_PY, "--repo", ARCHIVE, "--no-sign"])
    harness.check(
        "verify-green: generated archive passes the gate",
        proc.returncode == 0 and "VERIFY: PASS" in proc.stdout,
        f"exit {proc.returncode}\n{tail(proc.stdout, 20)}",
    )

    # --- Red: index hash mismatch ----------------------------------------------------
    red = os.path.join(WORK, "red-hash")
    shutil.rmtree(red, ignore_errors=True)
    shutil.copytree(ARCHIVE, red)
    index_path = os.path.join(red, "dists", "stable", "main", "binary-arm64", "Packages")
    text = open(index_path, encoding="utf-8").read()
    with open(index_path, "w", encoding="utf-8") as f:
        f.write(text.replace("Classic HobbyOS games", "Classic HobbyOS gamez", 1))
    proc = run([PYTHON, VERIFY_PY, "--repo", red, "--no-sign"])
    require_fail(harness, "verify-red-hash: tampered Packages is rejected", proc, "release-hashes")

    # --- Red: dependency closure -----------------------------------------------------
    dep_manifests = os.path.join(WORK, "dep-manifests")
    shutil.rmtree(dep_manifests, ignore_errors=True)
    os.makedirs(dep_manifests)
    with open(os.path.join(dep_manifests, "bad-dep.toml"), "w", encoding="utf-8") as f:
        f.write(
            'name = "hobbyos-bad-dep"\nversion = "1.0.0-1"\narch = "all"\ncomponent = "main"\n'
            'depends = ["hobbyos-does-not-exist (>= 2.0)"]\n'
            'description = """Package with an unresolvable dependency\nUsed by the host test suite.\n"""\n'
            'files = [{ dest = "/usr/share/hobbyos/bad-dep", text = "x\\n" }]\n'
        )
    bad_out = os.path.join(WORK, "bad-dep-out")
    shutil.rmtree(bad_out, ignore_errors=True)
    proc = run(build_cmd("--manifests", dep_manifests, "--arch", "all", "--out-dir", bad_out))
    if require_ok(harness, "verify-red-dep: bad package builds", proc):
        bad_repo = os.path.join(WORK, "red-dep")
        shutil.rmtree(bad_repo, ignore_errors=True)
        proc = run([PYTHON, REPO_PY, "--deb-dir", OUT, "--deb", os.path.join(bad_out, "hobbyos-bad-dep_1.0.0-1_all.deb"),
                    "--repo-dir", bad_repo, "--no-sign",
                    "--manifests", dep_manifests, "--manifests", MANIFESTS])
        if require_ok(harness, "verify-red-dep: repo including it builds", proc):
            proc = run([PYTHON, VERIFY_PY, "--repo", bad_repo, "--no-sign"])
            require_fail(harness, "verify-red-dep: missing Depends is rejected", proc, "dep-closure")

    # --- Red: architecture not in Release Architectures ------------------------------
    red = os.path.join(WORK, "red-arch")
    shutil.rmtree(red, ignore_errors=True)
    shutil.copytree(ARCHIVE, red)
    index_path = os.path.join(red, "dists", "stable", "main", "binary-arm64", "Packages")
    text = open(index_path, encoding="utf-8").read()
    with open(index_path, "w", encoding="utf-8") as f:
        f.write(text.replace("Architecture: arm64", "Architecture: riscv64", 1))
    refresh_release(red)
    proc = run([PYTHON, VERIFY_PY, "--repo", red, "--no-sign"])
    require_fail(harness, "verify-red-arch: package arch outside Release Architectures is rejected",
                 proc, "arch-coverage")

    # --- Red: package file absent from the pool --------------------------------------
    red = os.path.join(WORK, "red-pool")
    shutil.rmtree(red, ignore_errors=True)
    shutil.copytree(ARCHIVE, red)
    os.unlink(os.path.join(red, "pool", "main", "h", "hobbyos-games", "hobbyos-games_1.0.0-1_arm64.deb"))
    proc = run([PYTHON, VERIFY_PY, "--repo", red, "--no-sign"])
    require_fail(harness, "verify-red-pool: missing pool file is rejected",
                 proc, "absent from the pool")

    # --- Red: control lacks Installed-Size -------------------------------------------
    red_debs = os.path.join(WORK, "red-control-debs")
    shutil.rmtree(red_debs, ignore_errors=True)
    shutil.copytree(OUT, red_debs)
    repack_without_field(
        os.path.join(red_debs, "hobbyos-base_1.0.0-1_all.deb"),
        os.path.join(red_debs, "hobbyos-base_1.0.0-1_all.deb"),
        "Installed-Size",
    )
    red_repo = os.path.join(WORK, "red-control")
    shutil.rmtree(red_repo, ignore_errors=True)
    proc = run([PYTHON, REPO_PY, "--deb-dir", red_debs, "--repo-dir", red_repo, "--no-sign"])
    if require_ok(harness, "verify-red-control: archive with stripped Installed-Size builds", proc):
        proc = run([PYTHON, VERIFY_PY, "--repo", red_repo, "--no-sign"])
        require_fail(harness, "verify-red-control: missing Installed-Size is rejected",
                     proc, "control-fields")

    # --- Red: orphan pool file -------------------------------------------------------
    red = os.path.join(WORK, "red-orphan")
    shutil.rmtree(red, ignore_errors=True)
    shutil.copytree(ARCHIVE, red)
    orphan_dir = os.path.join(red, "pool", "main", "z", "hobbyos-orphan")
    os.makedirs(orphan_dir)
    shutil.copyfile(os.path.join(OUT, "hobbyos-base_1.0.0-1_all.deb"),
                    os.path.join(orphan_dir, "hobbyos-orphan_1.0.0-1_all.deb"))
    proc = run([PYTHON, VERIFY_PY, "--repo", red, "--no-sign"])
    require_fail(harness, "verify-red-orphan: pool .deb missing from every index is rejected",
                 proc, "pool-coverage")

    # --- Red: absent signature -------------------------------------------------------
    proc = run([PYTHON, VERIFY_PY, "--repo", ARCHIVE])
    require_fail(harness, "verify-red-signature-absent: unsigned archive fails when signatures are required",
                 proc, "signature-present")

    # --- Red: InRelease does not match Release ---------------------------------------
    red = os.path.join(WORK, "red-inrelease")
    shutil.rmtree(red, ignore_errors=True)
    shutil.copytree(ARCHIVE, red)
    dist = os.path.join(red, "dists", "stable")
    with open(os.path.join(dist, "InRelease"), "w", encoding="utf-8") as f:
        f.write(
            "-----BEGIN PGP SIGNED MESSAGE-----\n"
            "Hash: SHA256\n"
            "\n"
            "Origin: HobbyOS\n"
            "Label: HobbyOS\n"
            "-----BEGIN PGP SIGNATURE-----\n"
            "\n"
            "dGVzdA==\n"
            "-----END PGP SIGNATURE-----\n"
        )
    with open(os.path.join(dist, "Release.gpg"), "wb") as f:
        f.write(b"test")
    proc = run([PYTHON, VERIFY_PY, "--repo", red])
    require_fail(harness, "verify-red-signature-payload: stale InRelease payload is rejected",
                 proc, "does not match Release")

    # --- External allowlist is load-bearing ------------------------------------------
    proc = run([PYTHON, VERIFY_PY, "--repo", ARCHIVE, "--no-sign", "--no-external"])
    require_fail(harness, "verify-external: OS-image virtuals (hobbyos-gui) need the allowlist",
                 proc, "dep-closure")


# --------------------------------------------------------------------------------------
# Tests: signing (Linux CI / hosts with gpg + gpgv)
# --------------------------------------------------------------------------------------


def test_signing(harness: Harness) -> None:
    if not shutil.which("gpg") or not shutil.which("gpgv"):
        harness.skip("signing: signed archive verification", "gpg/gpgv not installed (runs on linuxci)")
        harness.skip("signing: tampered signature rejected", "gpg/gpgv not installed (runs on linuxci)")
        harness.skip("signing: wrong keyring rejected", "gpg/gpgv not installed (runs on linuxci)")
        return

    gpg_home = os.path.join(WORK, "gnupg")
    other_home = os.path.join(WORK, "gnupg-other")
    keyring = os.path.join(WORK, "test-archive-keyring.gpg")
    other_keyring = os.path.join(WORK, "other-keyring.gpg")
    signed = os.path.join(WORK, "repo-signed")
    try:
        for path in (gpg_home, other_home, signed):
            shutil.rmtree(path, ignore_errors=True)
        proc = run([
            PYTHON, REPO_PY, "--deb-dir", OUT, "--repo-dir", signed,
            "--gpg-home", gpg_home, "--gen-key", "--keyring-out", keyring,
        ])
        if not require_ok(harness, "signing: repo.py --gen-key produces a signed archive", proc):
            return
        dist = os.path.join(signed, "dists", "stable")
        harness.check(
            "signing: InRelease + Release.gpg written",
            os.path.getsize(os.path.join(dist, "InRelease")) > 0
            and os.path.getsize(os.path.join(dist, "Release.gpg")) > 0
            and os.path.getsize(keyring) > 0,
            "signature files missing",
        )
        proc = run([PYTHON, VERIFY_PY, "--repo", signed, "--keyring", keyring])
        harness.check(
            "signing: gpgv accepts the signed archive",
            proc.returncode == 0 and "VERIFY: PASS" in proc.stdout,
            f"exit {proc.returncode}\n{tail(proc.stdout, 20)}\n{tail(proc.stderr)}",
        )

        # Tampered detached signature.
        red = os.path.join(WORK, "red-signature")
        shutil.rmtree(red, ignore_errors=True)
        shutil.copytree(signed, red)
        gpg_path = os.path.join(red, "dists", "stable", "Release.gpg")
        data = bytearray(open(gpg_path, "rb").read())
        data[len(data) // 2] ^= 0xFF
        with open(gpg_path, "wb") as f:
            f.write(data)
        proc = run([PYTHON, VERIFY_PY, "--repo", red, "--keyring", keyring])
        require_fail(harness, "signing: tampered Release.gpg is rejected", proc, "signature-valid")

        # Wrong keyring.
        other_repo = os.path.join(WORK, "repo-other")
        shutil.rmtree(other_repo, ignore_errors=True)
        proc = run([
            PYTHON, REPO_PY, "--deb-dir", OUT, "--repo-dir", other_repo,
            "--gpg-home", other_home, "--gen-key", "--keyring-out", other_keyring,
        ])
        if require_ok(harness, "signing: second key generated for the wrong-keyring test", proc):
            proc = run([PYTHON, VERIFY_PY, "--repo", signed, "--keyring", other_keyring])
            require_fail(harness, "signing: archive signed by an untrusted key is rejected",
                         proc, "signature-valid")
    finally:
        # Never leave secret key material behind (this is a throwaway test home),
        # and stop its gpg-agent so later runs cannot attach to a deleted home.
        for home in (gpg_home, other_home):
            subprocess.run(
                ["gpgconf", "--kill", "gpg-agent"],
                env={**os.environ, "GNUPGHOME": home},
                capture_output=True,
                check=False,
            )
        shutil.rmtree(gpg_home, ignore_errors=True)
        shutil.rmtree(other_home, ignore_errors=True)


# --------------------------------------------------------------------------------------
# main
# --------------------------------------------------------------------------------------


def main(argv: list[str] | None = None) -> int:
    global VERBOSE
    parser = argparse.ArgumentParser(description="Host-side tests for tools/pkg")
    parser.add_argument("-v", "--verbose", action="store_true", help="echo every command")
    parser.add_argument("--keep", action="store_true", help="keep obj/pkg-tests after the run")
    args = parser.parse_args(argv)
    VERBOSE = args.verbose

    for tool in ("dpkg-deb",):
        if not shutil.which(tool):
            print(f"FATAL: {tool} not found in PATH (macOS: brew install dpkg)", file=sys.stderr)
            return 2

    manifests = load_manifests()
    if not manifests:
        print("FATAL: no manifests found", file=sys.stderr)
        return 2

    print(f"# workdir: {WORK}")
    print(f"# dpkg-deb: {shutil.which('dpkg-deb')}")
    print(f"# gpg: {shutil.which('gpg') or 'absent'}; gpgv: {shutil.which('gpgv') or 'absent'}")
    shutil.rmtree(WORK, ignore_errors=True)
    os.makedirs(WORK, exist_ok=True)
    make_fixtures(manifests, FIXTURES)
    make_tree_fixtures(manifests, FIXTURES)

    harness = Harness()
    test_build(harness, manifests)
    test_repo_and_verify(harness)
    test_signing(harness)

    print("-" * 72)
    if harness.skipped:
        print(f"SKIP {len(harness.skipped)}: " + "; ".join(f"{name} ({why})" for name, why in harness.skipped))
    if harness.failed:
        print(f"FAIL {harness.passed}/{harness.total}")
        for name, _detail in harness.failures:
            print(f"  - {name}")
        return 1
    print(f"PASS {harness.passed}/{harness.total}")
    if args.keep:
        print(f"# kept {WORK}")
    else:
        shutil.rmtree(WORK, ignore_errors=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
