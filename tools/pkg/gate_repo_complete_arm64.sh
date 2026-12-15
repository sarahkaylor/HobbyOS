#!/usr/bin/env bash
# tools/pkg/gate_repo_complete_arm64.sh — HobbyOS arm64/all repository completeness gate.
#
# Deterministic, host-only proof that the package manifests under
# tools/pkg/pkgs/*.toml produce a complete, signed and verifiable archive:
#
#   1. Strict build of every arm64/all manifest with build.py (no
#      --allow-missing), payloads from obj/arm.
#   2. Signed archive via repo.py (--architectures "arm64 all") and verify.py
#      PASS; Packages stanza count must equal the number of built .deb files.
#   3. Dependency closure for all built packages (Depends + Pre-Depends,
#      commas, | alternatives, version constraints, :any qualifiers) against
#      archive package names, Provides virtuals and Essential packages.
#   4. Required core packages present, with their required payload paths owned.
#   5. No duplicate file/tree ownership across arm64/all manifests and built
#      .deb contents.
#   6. Major native program / toolchain coverage across all built .deb files.
#
# Uses only python3, dpkg-deb, gpg/gpgv (via the existing tools). Does not run
# make or QEMU.
#
# Usage:
#   tools/pkg/gate_repo_complete_arm64.sh [--work-dir DIR]
#
# Exit: 0 PASS, 1 FAIL, 2 bad invocation/setup. Logs are written in WORK.
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
cd "$ROOT" || exit 2

WORK=""

usage() {
  sed -n '2,27p' "$0" | sed 's/^# \{0,1\}//'
  exit "${1:-0}"
}

while [ $# -gt 0 ]; do
  case "$1" in
    --work-dir)
      [ $# -ge 2 ] || { echo "gate_repo_complete_arm64: --work-dir needs a value" >&2; exit 2; }
      WORK=$2; shift 2 ;;
    --work-dir=*)
      WORK=${1#*=}; shift ;;
    -h|--help)
      usage 0 ;;
    *)
      echo "gate_repo_complete_arm64: unknown argument: $1" >&2
      usage 2 ;;
  esac
done

if [ -z "$WORK" ]; then
  WORK="$(mktemp -d "${TMPDIR:-/tmp}/hobbyos-repo-gate.XXXXXX")" || {
    echo "gate_repo_complete_arm64: mktemp failed" >&2
    exit 2
  }
fi
mkdir -p "$WORK" || {
  echo "gate_repo_complete_arm64: cannot create work dir: $WORK" >&2
  exit 2
}

python3 - "$ROOT" "$WORK" <<'PYGATE'
from __future__ import annotations

import glob
import os
import posixpath
import re
import shutil
import subprocess
import sys
import tomllib
from collections import defaultdict

ROOT = sys.argv[1]
WORK = sys.argv[2]
PKG_DIR = os.path.join(ROOT, "tools", "pkg")
MANIFESTS_DIR = os.path.join(PKG_DIR, "pkgs")
sys.path.insert(0, PKG_DIR)
from pkgcommon import parse_control, parse_stanzas  # noqa: E402

LOG_LINES: list[str] = []


def out(line: str = "") -> None:
    print(line)
    LOG_LINES.append(line)


def tail(path: str, n: int = 40) -> str:
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            lines = f.read().splitlines()
    except OSError:
        return f"(cannot read {path})"
    if len(lines) > n:
        lines = lines[-n:]
    return "\n".join(lines)


def run_logged(cmd: list[str], log_path: str) -> int:
    with open(log_path, "w", encoding="utf-8") as lf:
        lf.write("$ " + " ".join(cmd) + "\n")
        lf.flush()
        proc = subprocess.run(cmd, cwd=ROOT, stdout=lf, stderr=subprocess.STDOUT, check=False)
        lf.write(f"\n[exit {proc.returncode}]\n")
    return proc.returncode


def write_text(name: str, lines: list[str]) -> None:
    path = os.path.join(WORK, name)
    with open(path, "w", encoding="utf-8") as f:
        f.write("\n".join(lines) + ("\n" if lines else ""))


def read_text(path: str) -> str:
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            return f.read()
    except OSError:
        return ""


# --------------------------------------------------------------------------------------
# Workspace preparation
# --------------------------------------------------------------------------------------

debs_dir = os.path.join(WORK, "debs")
repo_dir = os.path.join(WORK, "repo")
for stale in (debs_dir, repo_dir):
    if os.path.isdir(stale):
        shutil.rmtree(stale)
    elif os.path.exists(stale):
        os.remove(stale)
os.makedirs(debs_dir, exist_ok=True)

out("=== HobbyOS repo completeness gate (arm64/all) ===")
out(f"work dir: {WORK}")
out("")

# --------------------------------------------------------------------------------------
# 1. Strict build: every arm64/all manifest must build (no --allow-missing)
# --------------------------------------------------------------------------------------

out("== 1. strict build (build.py --arch arm64, no --allow-missing) ==")
build_log = os.path.join(WORK, "build.log")
build_cmd = [
    "python3",
    "tools/pkg/build.py",
    "--arch",
    "arm64",
    "--build-dir",
    "obj/arm",
    "--out-dir",
    debs_dir,
]
build_rc = run_logged(build_cmd, build_log)
if build_rc != 0:
    out(f"BUILD: FAIL (build.py exit {build_rc}); log tail ({build_log}):")
    out(tail(build_log, 60))
    write_text("gate-summary.txt", LOG_LINES)
    sys.exit(1)

deb_files = sorted(glob.glob(os.path.join(debs_dir, "*.deb")))
n_debs = len(deb_files)
out(f"build.py: OK ({n_debs} .deb files -> {debs_dir})")
if n_debs == 0:
    out("BUILD: FAIL (no .deb files produced)")
    write_text("gate-summary.txt", LOG_LINES)
    sys.exit(1)
out("")

# --------------------------------------------------------------------------------------
# 2. Signed archive + verify.py + stanza count
# --------------------------------------------------------------------------------------

out("== 2. signed archive, verify.py and stanza count ==")
repo_log = os.path.join(WORK, "repo.log")
repo_cmd = [
    "python3",
    "tools/pkg/repo.py",
    "--deb-dir",
    debs_dir,
    "--repo-dir",
    repo_dir,
    "--architectures",
    "arm64 all",
    "--gpg-home",
    "tools/pkg/keys/gnupg",
]
repo_rc = run_logged(repo_cmd, repo_log)
repo_ok = repo_rc == 0
if repo_ok:
    out(f"repo.py: OK -> {repo_dir}")
else:
    out(f"repo.py: FAIL (exit {repo_rc}); log tail ({repo_log}):")
    out(tail(repo_log, 40))

verify_log = os.path.join(WORK, "verify.log")
verify_ok = False
verify_rc = None
if repo_ok:
    verify_cmd = [
        "python3",
        "tools/pkg/verify.py",
        "--repo",
        repo_dir,
        "--keyring",
        "tools/pkg/keys/hobbyos-archive.gpg",
    ]
    verify_rc = run_logged(verify_cmd, verify_log)
    verify_text = read_text(verify_log)
    verify_ok = verify_rc == 0 and "VERIFY: PASS" in verify_text
    if verify_ok:
        out("verify.py: PASS")
    else:
        out(f"verify.py: FAIL (exit {verify_rc}); log tail ({verify_log}):")
        out(tail(verify_log, 40))
else:
    with open(verify_log, "w", encoding="utf-8") as f:
        f.write("[skipped: repo.py failed]\n")
    out("verify.py: SKIPPED (repo.py failed)")

packages_files = sorted(
    glob.glob(os.path.join(repo_dir, "dists", "stable", "*", "binary-*", "Packages"))
)
if not packages_files and os.path.isdir(repo_dir):
    packages_files = sorted(
        p
        for p in glob.glob(os.path.join(repo_dir, "dists", "**", "Packages"), recursive=True)
        if os.path.basename(p) == "Packages"
    )

index_stanzas: list[dict[str, str]] = []
for pf in packages_files:
    index_stanzas.extend(parse_stanzas(read_text(pf)))
raw_stanza_count = len(index_stanzas)
# repo.py copies Arch: all stanzas into every binary-<arch> index as well as
# binary-all (Debian archive convention), so count distinct stanzas per .deb.
unique_stanzas: dict[object, dict[str, str]] = {}
for stanza in index_stanzas:
    key = stanza.get("Filename") or (
        stanza.get("Package"),
        stanza.get("Version"),
        stanza.get("Architecture"),
    )
    unique_stanzas[key] = stanza
stanza_count = len(unique_stanzas)
index_pkg_names = {s.get("Package", "").lower() for s in index_stanzas if s.get("Package")}
index_basenames = {
    os.path.basename(key) for key in unique_stanzas if isinstance(key, str)
}
deb_basenames = {os.path.basename(deb) for deb in deb_files}
stanza_ok = (
    repo_ok
    and stanza_count == n_debs
    and index_basenames == deb_basenames
)
out(
    f"Packages stanzas: {stanza_count} unique for {n_debs} .deb file(s) "
    f"({raw_stanza_count} raw across {len(packages_files)} index file(s))"
)
out("")

# --------------------------------------------------------------------------------------
# Inspect every built .deb (control + contents)
# --------------------------------------------------------------------------------------

controls: dict[str, dict[str, str]] = {}
entries_by_pkg: dict[str, list[tuple[str, bool]]] = {}
inspect_failures: list[str] = []


def read_deb_control(deb: str) -> dict[str, str]:
    proc = subprocess.run(
        ["dpkg-deb", "-f", deb], cwd=ROOT, capture_output=True, text=True, check=False
    )
    if proc.returncode != 0:
        raise RuntimeError(f"dpkg-deb -f {deb} failed: {proc.stderr.strip()}")
    return parse_control(proc.stdout)


def read_deb_contents(deb: str) -> list[tuple[str, bool]]:
    proc = subprocess.run(
        ["dpkg-deb", "-c", deb], cwd=ROOT, capture_output=True, text=True, check=False
    )
    if proc.returncode != 0:
        raise RuntimeError(f"dpkg-deb -c {deb} failed: {proc.stderr.strip()}")
    entries: list[tuple[str, bool]] = []
    for line in proc.stdout.splitlines():
        parts = line.split(None, 5)
        if len(parts) < 6:
            continue
        mode = parts[0]
        name = parts[5].strip()
        if " -> " in name:
            name = name.split(" -> ", 1)[0].strip()
        if name.startswith("./"):
            name = name[2:]
        name = name.lstrip("/")
        if not name or name == ".":
            continue
        is_dir = mode.startswith("d")
        if is_dir:
            name = name.rstrip("/")
        if not name:
            continue
        entries.append((name, is_dir))
    return entries


for deb in deb_files:
    try:
        control = read_deb_control(deb)
        entries = read_deb_contents(deb)
    except Exception as exc:  # noqa: BLE001 - report as gate failure
        inspect_failures.append(f"{os.path.basename(deb)}: {exc}")
        continue
    pkg = control.get("Package", "").lower()
    if not pkg:
        inspect_failures.append(f"{os.path.basename(deb)}: control has no Package field")
        continue
    if pkg in controls:
        inspect_failures.append(f"duplicate built package name: {pkg}")
        continue
    controls[pkg] = control
    entries_by_pkg[pkg] = entries

# --------------------------------------------------------------------------------------
# 3. Dependency closure (Depends + Pre-Depends) for all built packages
# --------------------------------------------------------------------------------------

ATOM_RE = re.compile(
    r"^(?P<name>[A-Za-z0-9][A-Za-z0-9+.-]*)"
    r"(?::(?P<qual>[A-Za-z0-9_-]+))?"
    r"(?:\s*\(\s*(?P<op><<|<=|>=|>>|=|<|>)\s*(?P<ver>[^)\s]+)\s*\))?$"
)
BUILD_PROFILE_RE = re.compile(r"<[^>]*>")
ARCH_LIST_RE = re.compile(r"\[[^\]]*\]")


def clean_atom(text: str) -> str:
    text = BUILD_PROFILE_RE.sub(" ", text)
    text = ARCH_LIST_RE.sub(" ", text)
    return text.strip()


virtual_names: set[str] = set()
for pkg in sorted(controls):
    provides = controls[pkg].get("Provides", "")
    for item in provides.split(","):
        item = clean_atom(item)
        if not item:
            continue
        m = ATOM_RE.match(item)
        if m:
            virtual_names.add(m.group("name").lower())

essential_names = {
    pkg
    for pkg, control in controls.items()
    if control.get("Essential", "").strip().lower() in ("yes", "true")
}
satisfiable_names = set(controls) | virtual_names | essential_names

dep_failures: list[str] = []
for pkg in sorted(controls):
    control = controls[pkg]
    for field in ("Pre-Depends", "Depends"):
        raw = control.get(field, "")
        if not raw.strip():
            continue
        text = " ".join(line.strip() for line in raw.splitlines())
        for clause in text.split(","):
            clause = clause.strip()
            if not clause:
                continue
            parsed_atoms: list[tuple[str, str | None, str | None]] = []
            unparseable = False
            for alt in clause.split("|"):
                atom = clean_atom(alt)
                if not atom:
                    continue
                m = ATOM_RE.match(atom)
                if not m:
                    unparseable = True
                    continue
                parsed_atoms.append(
                    (m.group("name").lower(), m.group("op"), m.group("ver"))
                )
            ok = any(name in satisfiable_names for name, _op, _ver in parsed_atoms)
            if ok:
                continue
            if not parsed_atoms:
                dep_failures.append(f"{pkg}: {field}: unparseable dependency {clause!r}")
                continue
            note = ""
            if any(
                name in ("hobbyos-gui", "hobbyos-console")
                for name, _op, _ver in parsed_atoms
            ) and not any(
                name in satisfiable_names for name, _op, _ver in parsed_atoms
            ):
                note = " (virtual not provided by any package in archive)"
            elif unparseable:
                note = " (partly unparseable clause)"
            dep_failures.append(f"{pkg}: {field} -> {clause}{note}")

# --------------------------------------------------------------------------------------
# 4. Required core packages and payloads
# --------------------------------------------------------------------------------------

REQUIRED_CORE = [
    "hobbyos-base",
    "hobbyos-archive-keyring",
    "hobbyos-kernel",
    "hobbyos-core",
    "hobbyos-x11",
]
REQUIRED_CORE_PAYLOADS = {
    "hobbyos-x11": ["/ICEWM.BIN", "/XSESSION.BIN", "/XHOBBY.BIN", "/X11", "/ICEWM"],
    "hobbyos-kernel": ["/boot/boot/hobbyos.bin"],
    "hobbyos-core": ["/SH.BIN", "/DESKTOP.BIN"],
}


def owns_path(pkg: str, path: str) -> bool:
    norm = path.strip("/")
    prefix = norm + "/"
    for entry, _is_dir in entries_by_pkg.get(pkg, []):
        if entry == norm or entry.startswith(prefix):
            return True
    return False


core_pkg_failures: list[str] = []
present_core = 0
for name in REQUIRED_CORE:
    if name not in controls:
        core_pkg_failures.append(f"missing required core package: {name}")
    elif index_pkg_names and name not in index_pkg_names:
        core_pkg_failures.append(f"required core package {name} missing from Packages index")
    else:
        present_core += 1

core_payload_failures: list[str] = []
core_payload_total = 0
for pkg, paths in REQUIRED_CORE_PAYLOADS.items():
    core_payload_total += len(paths)
    if pkg not in entries_by_pkg:
        core_payload_failures.append(
            f"{pkg}: package not built; cannot own {', '.join(paths)}"
        )
        continue
    for path in paths:
        if not owns_path(pkg, path):
            core_payload_failures.append(f"{pkg}: missing required payload {path}")

# --------------------------------------------------------------------------------------
# 5. Duplicate ownership: arm64/all manifests + built .deb contents
# --------------------------------------------------------------------------------------


def norm_abs_dest(dest: str) -> str:
    p = posixpath.normpath(dest)
    if not p.startswith("/"):
        p = "/" + p
    return p


manifest_entries: list[tuple[str, str, str]] = []
manifest_parse_failures: list[str] = []
for mf in sorted(glob.glob(os.path.join(MANIFESTS_DIR, "*.toml"))):
    try:
        with open(mf, "rb") as f:
            data = tomllib.load(f)
    except (OSError, tomllib.TOMLDecodeError) as exc:
        manifest_parse_failures.append(f"{os.path.basename(mf)}: {exc}")
        continue
    name = data.get("name")
    if not isinstance(name, str):
        continue
    arch_field = data.get("arch")
    if isinstance(arch_field, str):
        arches = [arch_field]
    elif isinstance(arch_field, list):
        arches = [a for a in arch_field if isinstance(a, str)]
    else:
        arches = []
    if not any(a in ("arm64", "all") for a in arches):
        continue
    for entry in data.get("files", []) or []:
        if not isinstance(entry, dict):
            continue
        entry_arch = entry.get("arch")
        if isinstance(entry_arch, str):
            e_arches = [entry_arch]
        elif isinstance(entry_arch, list):
            e_arches = [a for a in entry_arch if isinstance(a, str)]
        else:
            e_arches = []
        if e_arches and not any(a in ("arm64", "all") for a in e_arches):
            continue
        dest = entry.get("dest")
        if not isinstance(dest, str):
            continue
        kind = "tree" if "tree_src" in entry else "file"
        manifest_entries.append((name, kind, norm_abs_dest(dest)))

file_dest_owners: dict[str, set[str]] = defaultdict(set)
tree_dest_owners: dict[str, set[str]] = defaultdict(set)
for pkg, kind, dest in manifest_entries:
    if kind == "tree":
        tree_dest_owners[dest].add(pkg)
    else:
        file_dest_owners[dest].add(pkg)

manifest_dup_failures: list[str] = []
for dest, owners in sorted(file_dest_owners.items()):
    if len(owners) > 1:
        manifest_dup_failures.append(
            f"manifest duplicate dest {dest}: {', '.join(sorted(owners))}"
        )
for dest, owners in sorted(tree_dest_owners.items()):
    if len(owners) > 1:
        manifest_dup_failures.append(
            f"manifest duplicate tree dest {dest}: {', '.join(sorted(owners))}"
        )
for tree_dest, tree_owners in sorted(tree_dest_owners.items()):
    prefix = tree_dest.rstrip("/") + "/"
    for pkg, kind, dest in manifest_entries:
        if dest == tree_dest:
            if kind == "tree":
                continue
        elif not dest.startswith(prefix):
            continue
        for owner in sorted(tree_owners):
            if owner == pkg:
                continue
            msg = (
                f"manifest tree overlap: {owner} owns {tree_dest} "
                f"vs {pkg} {kind} {dest}"
            )
            if msg not in manifest_dup_failures:
                manifest_dup_failures.append(msg)
manifest_dup_failures = sorted(set(manifest_dup_failures))

deb_file_owners: dict[str, set[str]] = defaultdict(set)
for pkg, entries in entries_by_pkg.items():
    for entry, is_dir in entries:
        if not is_dir:
            deb_file_owners[entry].add(pkg)

deb_dup_failures: list[str] = []
for path, owners in sorted(deb_file_owners.items()):
    if len(owners) > 1:
        deb_dup_failures.append(
            f"deb duplicate file /{path}: {', '.join(sorted(owners))}"
        )

dup_failures = manifest_dup_failures + deb_dup_failures

# --------------------------------------------------------------------------------------
# 6. Major program coverage across all built .deb files
# --------------------------------------------------------------------------------------

EXPECTED_MAJOR_PROGRAMS = """
SH.BIN DESKTOP.BIN CONSOLE.BIN LS.BIN CAT.BIN GREP.BIN SED.BIN CALC.BIN
CLOCK.BIN DIFF.BIN EDITOR.BIN FILES.BIN FIND.BIN HEX.BIN NOTES.BIN SYSMON.BIN
TASKS.BIN UNIT.BIN PONG.BIN MILLIPED.BIN STARDUST.BIN NES.BIN XNIBBLER.BIN
XHOBBY.BIN ICEWM.BIN XSESSION.BIN XCALC.BIN XEYES.BIN ANTFARM.BIN BROWSER.BIN
GTK.BIN PAROLE.BIN SOFFICE.BIN SWRITER.BIN SCALC.BIN NANO.BIN MAKE.BIN TAR.BIN
MKFSFAT.BIN MCOPY.BIN CURSES.BIN INSTALL.BIN FBCON.BIN FSCKEXT4.BIN PS.BIN
FREE.BIN UPTIME.BIN KILL.BIN MONITOR.BIN PING.BIN NC.BIN IFCONFIG.BIN
SELFHOST.BIN BUILD_KERNEL.SH SRC.TAR DOOM.BIN DOOM1.WAD TOOLS/CLANG.BIN
TOOLS/LLD.BIN TOOLS/OBJCOPY.BIN LDHOBBY.SO LIBC.SO HDYN.BIN LSDYN.BIN
CATDYN.BIN WC.BIN HEAD.BIN TAIL.BIN CUT.BIN TR.BIN PASTE.BIN FOLD.BIN NL.BIN
COMM.BIN TSORT.BIN EXPAND.BIN UNEXPAND.BIN CKSUM.BIN MD5SUM.BIN TAC.BIN
CMP.BIN HEDGNU.BIN TAILGN.BIN
""".split()

owned_files: dict[str, set[str]] = defaultdict(set)
for pkg, entries in entries_by_pkg.items():
    for entry, is_dir in entries:
        if not is_dir:
            owned_files[entry].add(pkg)

missing_major: list[str] = []
coverage_lines: list[str] = []
for expected in EXPECTED_MAJOR_PROGRAMS:
    target = expected.strip("/")
    matches: list[str] = []
    for path in owned_files:
        if path == target or path.endswith("/" + target):
            matches.append(path)
    if matches:
        matches.sort()
        for match in matches:
            coverage_lines.append(
                f"OK {expected} -> /{match} [{', '.join(sorted(owned_files[match]))}]"
            )
    else:
        missing_major.append(expected)
        coverage_lines.append(f"MISSING {expected}")

# --------------------------------------------------------------------------------------
# 7. Summary table and failure details
# --------------------------------------------------------------------------------------

out("== 3-7. verification results ==")
out("")

rows: list[tuple[str, bool, str]] = [
    ("Strict arm64/all build", True, f"{n_debs} .deb file(s)"),
    (
        "Signed archive (repo.py)",
        repo_ok,
        f"architectures arm64 all; exit {repo_rc}",
    ),
    (
        "verify.py signature/archive",
        verify_ok,
        "VERIFY: PASS" if verify_ok else "not PASS",
    ),
    (
        "Packages stanzas == .deb count",
        stanza_ok,
        f"{stanza_count} unique / {raw_stanza_count} raw vs {n_debs} .deb(s)",
    ),
    (
        "Dependency closure (arm64/all)",
        len(dep_failures) == 0,
        f"{len(dep_failures)} failure(s)",
    ),
    (
        "Duplicate ownership",
        len(dup_failures) == 0,
        f"{len(dup_failures)} failure(s)",
    ),
    (
        "Required core packages",
        len(core_pkg_failures) == 0,
        f"{present_core}/{len(REQUIRED_CORE)} present",
    ),
    (
        "Required core payloads",
        len(core_payload_failures) == 0,
        f"{core_payload_total - sum(1 for f in core_payload_failures if 'missing required payload' in f)}/{core_payload_total} checked",
    ),
    (
        "Major program coverage",
        len(missing_major) == 0,
        f"{len(EXPECTED_MAJOR_PROGRAMS) - len(missing_major)}/{len(EXPECTED_MAJOR_PROGRAMS)} present ({len(missing_major)} missing)",
    ),
    (
        "Deb inspection",
        len(inspect_failures) == 0,
        f"{len(inspect_failures)} failure(s)",
    ),
    (
        "Manifest parse",
        len(manifest_parse_failures) == 0,
        f"{len(manifest_parse_failures)} failure(s)",
    ),
]

overall_ok = all(ok for _name, ok, _detail in rows)
name_width = max(len(name) for name, _ok, _detail in rows)
detail_width = max(len(detail) for _name, _ok, detail in rows)

out(f"{'CHECK'.ljust(name_width)}  {'RESULT':6}  {'DETAIL'.ljust(detail_width)}")
out(f"{'-' * name_width}  {'-' * 6}  {'-' * detail_width}")
for name, ok, detail in rows:
    out(f"{name.ljust(name_width)}  {('PASS' if ok else 'FAIL').ljust(6)}  {detail}")
out(f"{'-' * name_width}  {'-' * 6}  {'-' * detail_width}")
out(f"OVERALL: {'PASS' if overall_ok else 'FAIL'}")
out("")

fallback_failure = repo_ok and verify_rc is not None and not verify_ok
if fallback_failure:
    verify_fail_lines = [
        line.strip()
        for line in read_text(verify_log).splitlines()
        if "[FAIL]" in line
    ]
    if verify_fail_lines:
        out("verify.py failures:")
        for line in verify_fail_lines:
            out(f"  - {line}")
        out("")

if dep_failures:
    out("Dependency failures:")
    for failure in sorted(dep_failures):
        out(f"  - {failure}")
    out("")

if dup_failures:
    out("Duplicate ownership failures:")
    for failure in sorted(dup_failures):
        out(f"  - {failure}")
    out("")

if core_pkg_failures or core_payload_failures:
    out("Required core failures:")
    for failure in core_pkg_failures + core_payload_failures:
        out(f"  - {failure}")
    out("")

if missing_major:
    out("Missing major programs:")
    out("  - " + ", ".join(missing_major))
    out("")

if inspect_failures:
    out("Deb inspection failures:")
    for failure in inspect_failures:
        out(f"  - {failure}")
    out("")

if manifest_parse_failures:
    out("Manifest parse failures:")
    for failure in manifest_parse_failures:
        out(f"  - {failure}")
    out("")

write_text("dependency-failures.txt", sorted(dep_failures))
write_text("duplicate-failures.txt", sorted(dup_failures))
write_text("core-failures.txt", core_pkg_failures + core_payload_failures)
write_text("major-programs.txt", coverage_lines)
write_text("gate-summary.txt", LOG_LINES)

out(f"logs written to {WORK}")
out(f"  build.log repo.log verify.log gate-summary.txt")
out(f"  dependency-failures.txt duplicate-failures.txt core-failures.txt major-programs.txt")

sys.exit(0 if overall_ok else 1)
PYGATE
exit $?
