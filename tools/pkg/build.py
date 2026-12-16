#!/usr/bin/env python3
"""build.py - build HobbyOS ``.deb`` packages from declarative TOML manifests.

Manifest schema (one file per package under ``tools/pkg/pkgs/*.toml``), matching
``docs/pkg-repo-plan.md`` section 3::

    name = "hobbyos-games"
    version = "1.0.0-1"
    arch = "arm64"                  # "arm64" | "amd64" | "all" | [list of arches]
    component = "main"              # "main" | "hobbyos"
    section = "games"
    depends = ["hobbyos-base (>= 1.0)", "hobbyos-gui (>= 1.0)"]
    description = \"\"\"Classic HobbyOS games ...\"\"\"
    files = [
      { src = "$OBJ_DIR/pong.bin", dest = "/APPS/PONG.BIN", mode = "0755" },
    ]

``src`` is resolved against ``$OBJ_DIR`` (``--build-dir``), ``$REPO_ROOT``,
``$PKG_DIR`` (this directory) or ``$KEYS_DIR``; a ``text = "..."`` key may be used
instead of ``src`` to ship a small generated file (release notes, apt config, ...).

A file entry may carry ``arch = "arm64"`` (or a list of arches) to make it active
only when building that target architecture, so one manifest can ship different
payloads per arch (e.g. ``hobbyos.bin`` on arm64 vs ``hobbyos.boot.elf`` on amd64).
Instead of ``src``/``text``, an entry may use ``tree_src = "$OBJ_DIR/.../X11"`` with
``dest = "/X11"`` to install a directory tree: regular files and symlinks are
staged relative to the tree root, directories are recreated, and ``mode`` defaults
to preserving each file's mode (or 0644) rather than forcing one mode on the tree.

The tool stages each package into a temporary root and calls::

    dpkg-deb --root-owner-group -Zxz -b <root> <out>/<name>_<version>_<arch>.deb

so the resulting archives are Debian-13 (dpkg 1.22.x) installable: format 2.0,
xz-compressed control.tar/data.tar, no newer control fields.

Usage::

    python3 tools/pkg/build.py --arch arm64 --arch all
    python3 tools/pkg/build.py --arch both --out-dir obj/pkg
    python3 tools/pkg/build.py --pkg hobbyos-base --arch all
"""

from __future__ import annotations

import argparse
import os
import platform
import re
import shutil
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from pkgcommon import PkgError, file_hashes, require_tool  # noqa: E402

try:  # Python 3.11+
    import tomllib
except ModuleNotFoundError:  # pragma: no cover - old interpreters
    sys.exit("build.py: Python >= 3.11 is required (tomllib)")

PKG_DIR = os.path.dirname(os.path.abspath(__file__))
REPO_ROOT = os.path.dirname(os.path.dirname(PKG_DIR))
DEFAULT_MANIFESTS = os.path.join(PKG_DIR, "pkgs")
DEFAULT_KEYS_DIR = os.environ.get("HOBBYOS_KEYS_DIR") or os.path.join(PKG_DIR, "keys")
DEFAULT_MAINTAINER = "HobbyOS Packaging <packaging@hobbyos.local>"
#: Fixed timestamp for every staged file so repeated builds are byte-identical
#: (and so no package ever carries a build-host clock). Override with
#: SOURCE_DATE_EPOCH / --source-date-epoch.
DEFAULT_SOURCE_DATE_EPOCH = 1767225600  # 2026-01-01T00:00:00Z

VALID_ARCHES = ("arm64", "amd64", "all")
VALID_COMPONENTS = ("main", "hobbyos")
VALID_PRIORITIES = ("required", "important", "standard", "optional", "extra")

#: Keys allowed in a manifest file (anything else is a hard error: typo safety).
MANIFEST_KEYS = {
    "name",
    "version",
    "arch",
    "component",
    "section",
    "priority",
    "maintainer",
    "depends",
    "pre_depends",
    "recommends",
    "suggests",
    "enhances",
    "provides",
    "conflicts",
    "breaks",
    "replaces",
    "homepage",
    "source",
    "essential",
    "description",
    "files",
}
FILE_KEYS = {"src", "text", "tree_src", "dest", "mode", "arch"}

#: Control fields rendered from list-valued manifest keys, in Debian order.
LIST_FIELDS = (
    ("pre_depends", "Pre-Depends"),
    ("depends", "Depends"),
    ("recommends", "Recommends"),
    ("suggests", "Suggests"),
    ("enhances", "Enhances"),
    ("provides", "Provides"),
    ("conflicts", "Conflicts"),
    ("breaks", "Breaks"),
    ("replaces", "Replaces"),
)

_NAME_RE = re.compile(r"^[a-z0-9][a-z0-9+.-]+$")
_VERSION_RE = re.compile(r"^[0-9][A-Za-z0-9.+~:-]*$")
_SECTION_RE = re.compile(r"^[a-z0-9][a-z0-9+./-]*$")
_VAR_RE = re.compile(r"\$(?:\{([A-Za-z_][A-Za-z0-9_]*)\}|([A-Za-z_][A-Za-z0-9_]*))")


class ManifestError(PkgError):
    """A manifest is malformed or references something invalid."""


# --------------------------------------------------------------------------------------
# Manifest loading
# --------------------------------------------------------------------------------------


def _as_list(value, key: str, path: str) -> list[str]:
    if value is None:
        return []
    if isinstance(value, str):
        value = [value]
    if not isinstance(value, list) or any(not isinstance(v, str) for v in value):
        raise ManifestError(f"{path}: {key!r} must be a string or a list of strings")
    return [v.strip() for v in value if v.strip()]


def _check_arch(value, path: str) -> list[str]:
    arches = _as_list(value, "arch", path)
    if not arches:
        raise ManifestError(f"{path}: 'arch' is required")
    bad = [a for a in arches if a not in VALID_ARCHES]
    if bad:
        raise ManifestError(
            f"{path}: invalid arch {bad[0]!r} (expected one of {', '.join(VALID_ARCHES)})"
        )
    if len(set(arches)) != len(arches):
        raise ManifestError(f"{path}: duplicate arch entries in {arches}")
    return arches


def _check_file_arch(value, where: str) -> list[str]:
    """Validate an optional per-file ``arch`` selector (string or list)."""
    if value is None:
        return []
    arches = _as_list(value, "arch", where)
    if not arches:
        raise ManifestError(f"{where}: 'arch' must not be empty")
    bad = [a for a in arches if a not in VALID_ARCHES]
    if bad:
        raise ManifestError(
            f"{where}: invalid arch {bad[0]!r} (expected one of {', '.join(VALID_ARCHES)})"
        )
    if len(set(arches)) != len(arches):
        raise ManifestError(f"{where}: duplicate arch entries in {arches}")
    return arches


def entry_applies_to_arch(entry: dict, arch: str) -> bool:
    """True if a file entry is included when building target ``arch``."""
    arches = entry.get("arches") or []
    return not arches or "all" in arches or arch in arches


def _effective_entry_arches(arches: list[str]) -> set[str]:
    """Target arches an entry can be staged for (used for duplicate dest checks)."""
    if not arches or "all" in arches:
        return set(VALID_ARCHES)
    return set(arches)


def load_manifest(path: str) -> dict:
    """Load and validate one manifest, returning a normalized dict."""
    try:
        with open(path, "rb") as f:
            raw = tomllib.load(f)
    except tomllib.TOMLDecodeError as exc:
        raise ManifestError(f"{path}: TOML parse error: {exc}") from exc
    except OSError as exc:
        raise ManifestError(f"{path}: cannot read: {exc}") from exc

    unknown = sorted(set(raw) - MANIFEST_KEYS)
    if unknown:
        raise ManifestError(
            f"{path}: unknown manifest key(s) {', '.join(unknown)} "
            f"(allowed: {', '.join(sorted(MANIFEST_KEYS))})"
        )

    for required in ("name", "version", "arch", "description", "files"):
        if required not in raw:
            raise ManifestError(f"{path}: missing required key {required!r}")

    name = raw["name"]
    if not isinstance(name, str) or not _NAME_RE.match(name):
        raise ManifestError(f"{path}: invalid package name {name!r}")
    version = raw["version"]
    if not isinstance(version, str) or not _VERSION_RE.match(version):
        raise ManifestError(f"{path}: invalid version {version!r} (must start with a digit)")
    arches = _check_arch(raw["arch"], path)

    component = raw.get("component", "main")
    if component not in VALID_COMPONENTS:
        raise ManifestError(
            f"{path}: invalid component {component!r} "
            f"(expected {' or '.join(VALID_COMPONENTS)})"
        )
    section = raw.get("section", "misc")
    if not isinstance(section, str) or not _SECTION_RE.match(section):
        raise ManifestError(f"{path}: invalid section {section!r}")
    priority = raw.get("priority", "optional")
    if priority not in VALID_PRIORITIES:
        raise ManifestError(
            f"{path}: invalid priority {priority!r} "
            f"(expected one of {', '.join(VALID_PRIORITIES)})"
        )
    maintainer = raw.get("maintainer", DEFAULT_MAINTAINER)
    if not isinstance(maintainer, str) or "<" not in maintainer:
        raise ManifestError(f"{path}: maintainer must look like 'Name <email>'")

    description = raw["description"]
    if not isinstance(description, str) or not description.strip():
        raise ManifestError(f"{path}: description must be a non-empty string")

    lists = {key: _as_list(raw.get(key), key, path) for key, _field in LIST_FIELDS}
    for key, values in lists.items():
        for value in values:
            if "\n" in value:
                raise ManifestError(f"{path}: {key} entry contains a newline: {value!r}")

    files_raw = raw["files"]
    if not isinstance(files_raw, list) or not files_raw:
        raise ManifestError(f"{path}: 'files' must be a non-empty list of tables")
    files: list[dict] = []
    seen_dests: dict[str, set[str]] = {}
    for index, entry in enumerate(files_raw):
        where = f"{path}: files[{index}]"
        if not isinstance(entry, dict):
            raise ManifestError(f"{where}: must be a table")
        bad = sorted(set(entry) - FILE_KEYS)
        if bad:
            raise ManifestError(f"{where}: unknown key(s) {', '.join(bad)}")
        dest = entry.get("dest")
        if not isinstance(dest, str) or not dest.startswith("/") or dest in ("/", ""):
            raise ManifestError(f"{where}: 'dest' must be an absolute path")
        norm = os.path.normpath(dest)
        if ".." in norm.split("/") or norm != dest or dest.endswith("/"):
            raise ManifestError(f"{where}: 'dest' must be normalized (got {dest!r})")
        entry_arches = _check_file_arch(entry.get("arch"), where)
        effective = _effective_entry_arches(entry_arches)
        if dest in seen_dests and seen_dests[dest] & effective:
            raise ManifestError(f"{where}: duplicate dest {dest!r}")
        seen_dests[dest] = seen_dests.get(dest, set()) | effective
        has_src = "src" in entry
        has_text = "text" in entry
        has_tree = "tree_src" in entry
        if sum((has_src, has_text, has_tree)) != 1:
            raise ManifestError(
                f"{where}: exactly one of 'src', 'text' or 'tree_src' is required"
            )
        if has_tree and "mode" not in entry:
            mode_int = None  # preserve each staged file's own mode (or 0644)
        else:
            mode = entry.get("mode", "0644")
            if not isinstance(mode, str) or not re.match(r"^0?[0-7]{3}$", mode):
                raise ManifestError(f"{where}: mode {mode!r} is not octal (e.g. \"0755\")")
            mode_int = int(mode, 8)
            if mode_int > 0o7777 or mode_int & 0o7000:
                raise ManifestError(f"{where}: mode {mode!r} is not a valid file mode")
        item = {"dest": dest, "mode": mode_int, "arches": entry_arches}
        if has_src:
            if not isinstance(entry["src"], str) or not entry["src"].strip():
                raise ManifestError(f"{where}: 'src' must be a non-empty string")
            item["src"] = entry["src"].strip()
        elif has_text:
            if not isinstance(entry["text"], str):
                raise ManifestError(f"{where}: 'text' must be a string")
            item["text"] = entry["text"]
        else:
            if not isinstance(entry["tree_src"], str) or not entry["tree_src"].strip():
                raise ManifestError(f"{where}: 'tree_src' must be a non-empty string")
            item["tree_src"] = entry["tree_src"].strip()
        files.append(item)

    files.sort(key=lambda f: f["dest"])

    return {
        "path": path,
        "name": name,
        "version": version,
        "arches": arches,
        "component": component,
        "section": section,
        "priority": priority,
        "maintainer": maintainer,
        "description": description,
        "lists": lists,
        "homepage": raw.get("homepage"),
        "source": raw.get("source"),
        "essential": bool(raw.get("essential", False)),
        "files": files,
    }


def load_manifests(manifests_dirs) -> list[dict]:
    """Load every ``*.toml`` manifest from one or more directories."""
    if isinstance(manifests_dirs, str):
        manifests_dirs = [manifests_dirs]
    paths: list[str] = []
    for manifests_dir in manifests_dirs:
        if not os.path.isdir(manifests_dir):
            raise ManifestError(f"manifest directory not found: {manifests_dir}")
        paths.extend(
            os.path.join(manifests_dir, name)
            for name in sorted(os.listdir(manifests_dir))
            if name.endswith(".toml") and not name.startswith("._")
        )
    if not paths:
        raise ManifestError(f"no *.toml manifests in {', '.join(manifests_dirs)}")
    manifests = [load_manifest(p) for p in paths]
    names = [m["name"] for m in manifests]
    dupes = sorted({n for n in names if names.count(n) > 1})
    if dupes:
        raise ManifestError(f"duplicate package name(s) across manifests: {', '.join(dupes)}")
    return manifests


# --------------------------------------------------------------------------------------
# Source expansion / selection
# --------------------------------------------------------------------------------------


def host_arch() -> str:
    machine = platform.machine().lower()
    if machine in ("arm64", "aarch64"):
        return "arm64"
    if machine in ("x86_64", "amd64", "i386", "i686"):
        return "amd64"
    return "arm64"


def parse_arch_args(values: list[str] | None) -> list[str]:
    """Expand repeatable/comma-separated --arch values (``both`` = amd64+arm64)."""
    requested: list[str] = []
    for value in values or []:
        for part in value.split(","):
            part = part.strip()
            if not part:
                continue
            if part == "both":
                for arch in ("arm64", "amd64"):
                    if arch not in requested:
                        requested.append(arch)
                continue
            if part not in VALID_ARCHES:
                raise ManifestError(
                    f"invalid --arch {part!r} (expected arm64, amd64, all, both)"
                )
            if part not in requested:
                requested.append(part)
    if not requested:
        requested = [host_arch(), "all"]
    return requested


def default_build_dir(repo_root: str, arch: str) -> str:
    """``obj/<arch>`` per the plan; HobbyOS builds x86_64 under ``obj/intel``."""
    candidates = [os.path.join(repo_root, "obj", arch)]
    if arch == "amd64":
        candidates.append(os.path.join(repo_root, "obj", "intel"))
    for candidate in candidates:
        if os.path.isdir(candidate):
            return candidate
    return candidates[0]


def expand_src(src: str, variables: dict[str, str]) -> str:
    """Expand ``$VAR``/``${VAR}`` in a manifest source path (no build-host leakage)."""

    def repl(match: re.Match) -> str:
        name = match.group(1) or match.group(2)
        if name in variables:
            return variables[name]
        if name in os.environ:
            return os.environ[name]
        raise ManifestError(f"unknown variable ${name} in source path {src!r}")

    return _VAR_RE.sub(repl, src)


def resolve_src(src: str, variables: dict[str, str], repo_root: str) -> str:
    expanded = expand_src(src, variables)
    if not os.path.isabs(expanded):
        expanded = os.path.join(repo_root, expanded)
    return os.path.normpath(expanded)


# --------------------------------------------------------------------------------------
# Staging / control generation
# --------------------------------------------------------------------------------------


def _stage_tree(entry: dict, dest_rel: str, target: str, variables: dict[str, str],
                repo_root: str, staged: list[tuple[str, int, bool]],
                seen_payload: set[str]) -> int:
    """Stage a directory tree (regular files + symlinks, dirs recreated)."""
    src_root = resolve_src(entry["tree_src"], variables, repo_root)
    if not os.path.isdir(src_root):
        raise PkgError(f"missing source tree: {entry['tree_src']} -> {src_root}")
    total = 0

    def walk(rel_dir: str) -> None:
        nonlocal total
        src_dir = os.path.join(src_root, *rel_dir.split("/")) if rel_dir else src_root
        dest_dir = os.path.join(target, *rel_dir.split("/")) if rel_dir else target
        os.makedirs(dest_dir, mode=0o755, exist_ok=True)
        for name in sorted(os.listdir(src_dir)):
            src_path = os.path.join(src_dir, name)
            rel = f"{rel_dir}/{name}" if rel_dir else name
            rel_dest = f"{dest_rel}/{rel}"
            dest_path = os.path.join(dest_dir, name)
            if rel_dest in seen_payload:
                raise PkgError(f"duplicate payload path {rel_dest!r}")
            if os.path.islink(src_path):
                seen_payload.add(rel_dest)
                os.symlink(os.readlink(src_path), dest_path)
                staged.append((rel_dest, 0, False))
            elif os.path.isdir(src_path):
                walk(rel)
            elif os.path.isfile(src_path):
                seen_payload.add(rel_dest)
                shutil.copyfile(src_path, dest_path)
                mode = entry["mode"]
                if mode is None:
                    mode = os.stat(src_path).st_mode & 0o777
                    if not mode:
                        mode = 0o644
                os.chmod(dest_path, mode)
                size = os.path.getsize(dest_path)
                staged.append((rel_dest, size, True))
                total += size
            else:
                raise PkgError(f"unsupported file type in source tree: {src_path}")

    walk("")
    return total


def build_unit(manifest: dict, arch: str, repo_root: str, build_dir: str, keys_dir: str,
               source_date_epoch: int, staging_root: str) -> dict:
    """Stage one (package, arch) pair and return the staged root + metadata."""
    variables = {
        "OBJ_DIR": build_dir,
        "REPO_ROOT": repo_root,
        "PKG_DIR": PKG_DIR,
        "KEYS_DIR": keys_dir,
        "ARCH": arch,
    }
    root = staging_root
    os.makedirs(os.path.join(root, "DEBIAN"), mode=0o755)
    total_bytes = 0
    staged: list[tuple[str, int, bool]] = []
    seen_payload: set[str] = set()

    for entry in manifest["files"]:
        if not entry_applies_to_arch(entry, arch):
            continue
        dest_rel = entry["dest"].lstrip("/")
        target = os.path.join(root, dest_rel)
        norm_root = os.path.normpath(root)
        if os.path.normpath(target) != norm_root and not os.path.normpath(target).startswith(
            norm_root + os.sep
        ):
            raise ManifestError(f"dest escapes staging root: {entry['dest']!r}")
        os.makedirs(os.path.dirname(target), mode=0o755, exist_ok=True)
        if "tree_src" in entry:
            total_bytes += _stage_tree(
                entry, dest_rel, target, variables, repo_root, staged, seen_payload
            )
            continue
        if dest_rel in seen_payload:
            raise PkgError(f"duplicate payload path {dest_rel!r}")
        seen_payload.add(dest_rel)
        if "text" in entry:
            data = entry["text"].encode("utf-8")
            with open(target, "wb") as f:
                f.write(data)
            size = len(data)
        else:
            src = resolve_src(entry["src"], variables, repo_root)
            if not os.path.isfile(src):
                raise PkgError(f"missing source file: {entry['src']} -> {src}")
            shutil.copyfile(src, target)
            size = os.path.getsize(target)
        os.chmod(target, entry["mode"])
        staged.append((dest_rel, size, True))
        total_bytes += size

    installed_kib = sum((size + 1023) // 1024 for _p, size, _r in staged)
    control = render_control_for(manifest, arch, installed_kib)
    with open(os.path.join(root, "DEBIAN", "control"), "w", encoding="utf-8") as f:
        f.write(control)
    os.chmod(os.path.join(root, "DEBIAN", "control"), 0o644)

    # dpkg --verify support: md5sums over the shipped regular files, sorted by path.
    md5_lines = []
    for dest_rel, _size, is_regular in sorted(staged):
        if not is_regular:
            continue
        md5 = file_hashes(os.path.join(root, dest_rel))[1]
        md5_lines.append(f"{md5}  {dest_rel}")
    with open(os.path.join(root, "DEBIAN", "md5sums"), "w", encoding="utf-8") as f:
        f.write("\n".join(md5_lines) + ("\n" if md5_lines else ""))
    os.chmod(os.path.join(root, "DEBIAN", "md5sums"), 0o644)

    # Fixed mtimes: reproducible archives, never a build-host timestamp.
    for dirpath, dirnames, filenames in os.walk(root):
        os.utime(dirpath, (source_date_epoch, source_date_epoch))
        for dirname in dirnames:
            path = os.path.join(dirpath, dirname)
            if os.path.islink(path):
                os.utime(path, (source_date_epoch, source_date_epoch), follow_symlinks=False)
        for filename in filenames:
            path = os.path.join(dirpath, filename)
            os.utime(
                path,
                (source_date_epoch, source_date_epoch),
                follow_symlinks=not os.path.islink(path),
            )

    return {
        "root": root,
        "files": len(staged),
        "installed_kib": installed_kib,
        "bytes": total_bytes,
        "control": control,
    }


def render_control_for(manifest: dict, arch: str, installed_kib: int) -> str:
    """Render the DEBIAN/control body (field order matches Debian convention)."""
    field_order: list[str] = ["Package"]
    fields: dict[str, str] = {"Package": manifest["name"]}
    if manifest.get("source"):
        field_order.append("Source")
        fields["Source"] = manifest["source"]
    field_order += ["Version", "Section", "Priority", "Architecture"]
    fields["Version"] = manifest["version"]
    fields["Section"] = manifest["section"]
    fields["Priority"] = manifest["priority"]
    fields["Architecture"] = arch
    if manifest["essential"]:
        field_order.append("Essential")
        fields["Essential"] = "yes"
    field_order.append("Maintainer")
    fields["Maintainer"] = manifest["maintainer"]
    field_order.append("Installed-Size")
    fields["Installed-Size"] = str(installed_kib)
    for key, field in LIST_FIELDS:
        values = manifest["lists"].get(key) or []
        if values:
            field_order.append(field)
            fields[field] = ", ".join(values)
    if manifest.get("homepage"):
        field_order.append("Homepage")
        fields["Homepage"] = manifest["homepage"]
    field_order.append("Description")

    description_lines = manifest["description"].strip("\n").split("\n")
    while description_lines and not description_lines[0].strip():
        description_lines.pop(0)
    while description_lines and not description_lines[-1].strip():
        description_lines.pop()
    fields["Description"] = "\n".join(description_lines)

    out = []
    for key in field_order:
        value = fields[key]
        if key == "Description":
            parts = value.split("\n")
            out.append(f"Description: {parts[0].rstrip()}")
            for line in parts[1:]:
                text = line.rstrip()
                out.append(" " + (text if text.strip() else "."))
        else:
            out.append(f"{key}: {value}")
    return "\n".join(out) + "\n"


def normalize_deb_timestamps(path: str, epoch: int) -> None:
    """Pin the ar member mtimes inside a .deb to ``epoch``.

    ``dpkg-deb`` stamps every ar member header with the current time, which makes
    otherwise identical builds differ byte-for-byte. dpkg and apt look members up
    by name and ignore those fields, so pinning them is safe and gives us
    reproducible .deb files (the same trick reproducible-build tooling uses).
    """
    stamp = f"{epoch:<12d}".encode("ascii")
    if len(stamp) != 12:
        raise PkgError(f"source date epoch {epoch} does not fit an ar header")
    with open(path, "r+b") as f:
        if f.read(8) != b"!<arch>\n":
            raise PkgError(f"{path}: not a Debian ar archive")
        while True:
            header_start = f.tell()
            header = f.read(60)
            if len(header) < 60:
                break
            size_field = header[48:58].decode("ascii", "replace").strip()
            if not size_field.isdigit():
                raise PkgError(f"{path}: malformed ar member header")
            size = int(size_field)
            f.seek(header_start)
            f.write(header[:16] + stamp + header[28:])
            f.seek(header_start + 60 + size + (size % 2))


# --------------------------------------------------------------------------------------
# CLI
# --------------------------------------------------------------------------------------


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        prog="build.py",
        description="Build HobbyOS .deb packages from tools/pkg/pkgs/*.toml manifests",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog=(
            "examples:\n"
            "  python3 tools/pkg/build.py --arch arm64 --arch all\n"
            "  python3 tools/pkg/build.py --arch both --out-dir obj/pkg\n"
            "  python3 tools/pkg/build.py --pkg hobbyos-games --arch arm64\n"
            "  python3 tools/pkg/build.py --arch both --allow-missing --list\n"
        ),
    )
    parser.add_argument(
        "--arch",
        action="append",
        metavar="ARCH",
        help="arm64 | amd64 | all | both (repeatable/comma separated; "
        "default: host arch + all)",
    )
    parser.add_argument("--pkg", action="append", metavar="NAME", help="build only this package (repeatable)")
    parser.add_argument(
        "--manifests",
        action="append",
        metavar="DIR",
        help="manifest directory (repeatable; default: tools/pkg/pkgs)",
    )
    parser.add_argument("--out-dir", default=os.path.join(REPO_ROOT, "obj", "pkg"), help="output directory for .debs")
    parser.add_argument(
        "--build-dir",
        help="staging source for $OBJ_DIR (default: obj/<arch>, or obj/intel for amd64)",
    )
    parser.add_argument("--repo-root", default=REPO_ROOT, help="source of $REPO_ROOT (default: repo root)")
    parser.add_argument("--keys-dir", default=DEFAULT_KEYS_DIR, help="source of $KEYS_DIR (default: tools/pkg/keys)")
    parser.add_argument(
        "--allow-missing",
        action="store_true",
        help="skip packages whose payload is missing (WARNING) instead of failing",
    )
    parser.add_argument("--list", action="store_true", help="list the selected packages and exit")
    parser.add_argument(
        "--source-date-epoch",
        type=int,
        default=int(os.environ.get("SOURCE_DATE_EPOCH", DEFAULT_SOURCE_DATE_EPOCH)),
        help="fixed mtime for staged files (default: 2026-01-01T00:00:00Z)",
    )
    parser.add_argument("--quiet", action="store_true", help="only print errors and the summary")
    args = parser.parse_args(argv)

    try:
        require_tool("dpkg-deb")
        requested = parse_arch_args(args.arch)
        manifests = load_manifests(args.manifests or [DEFAULT_MANIFESTS])
        if args.pkg:
            wanted = set(args.pkg)
            known = {m["name"] for m in manifests}
            unknown = sorted(wanted - known)
            if unknown:
                raise ManifestError(
                    f"--pkg {', '.join(unknown)} not found in the manifest dir(s) "
                    f"(known: {', '.join(sorted(known))})"
                )
            manifests = [m for m in manifests if m["name"] in wanted]

        units: list[tuple[dict, str]] = []
        native_requested = [a for a in requested if a != "all"]
        for manifest in manifests:
            for arch in manifest["arches"]:
                if arch == "all":
                    # Arch-independent packages belong to every archive that has a
                    # native architecture: a repo without hobbyos-base/keyring would
                    # be unusable. `--arch all` alone still means "only these".
                    if "all" in requested or native_requested:
                        units.append((manifest, arch))
                elif arch in requested:
                    units.append((manifest, arch))
        units.sort(key=lambda u: (u[0]["name"], u[1]))
    except PkgError as exc:
        print(f"build.py: ERROR: {exc}", file=sys.stderr)
        return 2

    if not units:
        print(
            f"build.py: ERROR: no packages selected (requested arches: "
            f"{', '.join(requested)}; manifests: {args.manifests})",
            file=sys.stderr,
        )
        return 2

    # Preflight: resolve every source path before building anything, so a missing
    # payload is reported once and no half-published output set is produced.
    missing: dict[tuple[str, str], list[str]] = {}
    for manifest, arch in units:
        build_dir = args.build_dir or default_build_dir(args.repo_root, arch)
        variables = {
            "OBJ_DIR": build_dir,
            "REPO_ROOT": args.repo_root,
            "PKG_DIR": PKG_DIR,
            "KEYS_DIR": args.keys_dir,
            "ARCH": arch,
        }
        absent = []
        for entry in manifest["files"]:
            if not entry_applies_to_arch(entry, arch):
                continue
            if "text" in entry:
                continue
            try:
                if "tree_src" in entry:
                    src = resolve_src(entry["tree_src"], variables, args.repo_root)
                    if not os.path.isdir(src):
                        absent.append(f"{entry['tree_src']} (looked for {src})")
                else:
                    src = resolve_src(entry["src"], variables, args.repo_root)
                    if not os.path.isfile(src):
                        absent.append(f"{entry['src']} (looked for {src})")
            except PkgError as exc:
                print(f"build.py: ERROR: {manifest['path']}: {exc}", file=sys.stderr)
                return 2
        if absent:
            missing[(manifest["name"], arch)] = absent

    if missing and not args.allow_missing:
        print("build.py: ERROR: missing payload files:", file=sys.stderr)
        for (name, arch), entries in sorted(missing.items()):
            for entry in entries:
                print(f"  {name} [{arch}]: {entry}", file=sys.stderr)
        print(
            "build.py: build the OS first (make ARCH=... ) or pass --allow-missing "
            "to skip these packages with a warning",
            file=sys.stderr,
        )
        return 2
    if missing:
        for (name, arch), entries in sorted(missing.items()):
            preview = ", ".join(entries[:3])
            more = f" (+{len(entries) - 3} more)" if len(entries) > 3 else ""
            print(
                f"build.py: WARNING: skipping {name} [{arch}]: "
                f"{len(entries)} missing payload file(s): {preview}{more}",
                file=sys.stderr,
            )

    if args.list:
        for manifest, arch in units:
            status = "SKIP" if (manifest["name"], arch) in missing else "build"
            active = sum(
                1 for entry in manifest["files"] if entry_applies_to_arch(entry, arch)
            )
            print(
                f"{status:5s} {manifest['name']:28s} {manifest['version']:12s} "
                f"{arch:5s} {manifest['component']:7s} {active} file(s)"
            )
        return 0

    os.makedirs(args.out_dir, exist_ok=True)
    built: list[dict] = []
    failures = 0
    for manifest, arch in units:
        if (manifest["name"], arch) in missing:
            continue
        build_dir = args.build_dir or default_build_dir(args.repo_root, arch)
        filename = f"{manifest['name']}_{manifest['version']}_{arch}.deb"
        out_path = os.path.join(args.out_dir, filename)
        staging = tempfile.mkdtemp(prefix=f"hobbyos-{manifest['name']}-{arch}-")
        try:
            info = build_unit(
                manifest,
                arch,
                args.repo_root,
                build_dir,
                args.keys_dir,
                args.source_date_epoch,
                os.path.join(staging, "root"),
            )
            cmd = [
                require_tool("dpkg-deb"),
                "--root-owner-group",
                "-Zxz",
                "-b",
                info["root"],
                out_path,
            ]
            proc = subprocess.run(cmd, capture_output=True, text=True, check=False)
            if proc.returncode != 0:
                failures += 1
                print(
                    f"build.py: ERROR: dpkg-deb failed for {manifest['name']} [{arch}]: "
                    f"{proc.stderr.strip() or proc.stdout.strip()}",
                    file=sys.stderr,
                )
                continue
            try:
                normalize_deb_timestamps(out_path, args.source_date_epoch)
            except (PkgError, OSError) as exc:
                failures += 1
                print(
                    f"build.py: ERROR: cannot normalize {out_path}: {exc}",
                    file=sys.stderr,
                )
                continue
            size = os.path.getsize(out_path)
            built.append(
                {
                    "name": manifest["name"],
                    "version": manifest["version"],
                    "arch": arch,
                    "path": out_path,
                    "size": size,
                    "files": info["files"],
                    "installed_kib": info["installed_kib"],
                    "control": info["control"],
                }
            )
            if not args.quiet:
                print(
                    f"build: {manifest['name']} {manifest['version']} ({arch}) -> {filename} "
                    f"  {info['files']} file(s), Installed-Size {info['installed_kib']} KiB, "
                    f"{size} bytes"
                )
        except PkgError as exc:
            failures += 1
            print(f"build.py: ERROR: {manifest['name']} [{arch}]: {exc}", file=sys.stderr)
        finally:
            shutil.rmtree(staging, ignore_errors=True)

    skipped = len(missing)
    print(
        f"build: {len(built)} package(s) written to {args.out_dir}"
        + (f", {skipped} skipped" if skipped else "")
        + (f", {failures} failed" if failures else "")
    )
    if failures:
        return 1
    if skipped and not args.allow_missing:
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
