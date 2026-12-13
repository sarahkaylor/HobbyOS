#!/usr/bin/env python3
"""Shared helpers for the HobbyOS packaging toolchain (build.py / repo.py / verify.py).

Everything here is deliberately dependency-free (stdlib only) so the toolchain runs
with a plain ``python3 tools/pkg/<tool>.py`` on macOS and on Linux CI hosts.

Contents
--------
* dpkg version comparison (``dpkg_version_compare`` / ``version_satisfies``)
* Debian control-file parsing/rendering (multi-line ``Description`` aware)
* deterministic byte hashing + deterministic gzip/xz writers (reproducible indexes)
"""

from __future__ import annotations

import gzip
import hashlib
import lzma
import os
import shutil
import subprocess

# --------------------------------------------------------------------------------------
# Errors
# --------------------------------------------------------------------------------------


class PkgError(Exception):
    """Any user-facing packaging error (manifest, deb, repo layout, ...)."""


class ControlError(PkgError):
    """A Debian control file / Packages stanza could not be parsed."""


# --------------------------------------------------------------------------------------
# Hashing / deterministic compression
# --------------------------------------------------------------------------------------


def file_hashes(path: str) -> tuple[int, str, str, str]:
    """Return ``(size, md5, sha1, sha256)`` of a file, read in 1 MiB chunks."""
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


def gzip_bytes(data: bytes, level: int = 9) -> bytes:
    """Deterministic gzip (mtime 0, fixed OS byte) so indexes are reproducible."""
    return gzip.compress(data, compresslevel=level, mtime=0)


def xz_bytes(data: bytes, preset: int = 6) -> bytes:
    """Deterministic .xz stream (liblzma single-threaded preset)."""
    return lzma.compress(data, format=lzma.FORMAT_XZ, preset=preset)


# --------------------------------------------------------------------------------------
# dpkg version comparison
# --------------------------------------------------------------------------------------


def _order(ch: str) -> int:
    """dpkg's character ordering: '~' < end-of-string < letters < everything else."""
    if not ch:
        return 0
    if ch.isdigit():
        return 0
    if ch.isalpha():
        return ord(ch)
    if ch == "~":
        return -1
    return ord(ch) + 256


def _verrevcmp(a: str, b: str) -> int:
    """dpkg's verrevcmp() on the upstream-version / revision parts."""
    i = j = 0
    la, lb = len(a), len(b)
    while i < la or j < lb:
        first_diff = 0
        # Non-digit run.
        while (i < la and not a[i].isdigit()) or (j < lb and not b[j].isdigit()):
            ac = _order(a[i]) if i < la and not a[i].isdigit() else 0
            bc = _order(b[j]) if j < lb and not b[j].isdigit() else 0
            if ac != bc:
                return ac - bc
            i += 1
            j += 1
        # Numeric run: skip leading zeros, compare digit by digit.
        while i < la and a[i] == "0":
            i += 1
        while j < lb and b[j] == "0":
            j += 1
        while i < la and j < lb and a[i].isdigit() and b[j].isdigit():
            if not first_diff:
                first_diff = ord(a[i]) - ord(b[j])
            i += 1
            j += 1
        if i < la and a[i].isdigit():
            return 1
        if j < lb and b[j].isdigit():
            return -1
        if first_diff:
            return first_diff
    return 0


def _split_version(version: str) -> tuple[int, str, str]:
    """Split ``[epoch:]upstream[-revision]`` into its three comparable parts."""
    epoch = 0
    rest = version
    if ":" in rest:
        head, _, tail = rest.partition(":")
        if head.isdigit():
            epoch = int(head)
            rest = tail
    if "-" in rest:
        upstream, _, revision = rest.rpartition("-")
    else:
        upstream, revision = rest, ""
    return epoch, upstream, revision


def dpkg_version_compare(a: str, b: str) -> int:
    """Return -1/0/1 exactly like ``dpkg --compare-versions`` (epoch aware)."""
    ea, ua, ra = _split_version(a)
    eb, ub, rb = _split_version(b)
    if ea != eb:
        return -1 if ea < eb else 1
    rc = _verrevcmp(ua, ub)
    if rc:
        return -1 if rc < 0 else 1
    rc = _verrevcmp(ra, rb)
    if rc:
        return -1 if rc < 0 else 1
    return 0


_OP_ALIASES = {
    "=": "eq",
    "==": "eq",
    "eq": "eq",
    ">=": "ge",
    "ge": "ge",
    "<=": "le",
    "le": "le",
    ">>": "gt",
    ">": "gt",
    "gt": "gt",
    "<<": "lt",
    "<": "lt",
    "lt": "lt",
}


def version_satisfies(have: str, op: str, want: str) -> bool:
    """True if ``have <op> want`` holds in dpkg semantics (unknown op -> False)."""
    norm = _OP_ALIASES.get(op.strip())
    if norm is None:
        raise PkgError(f"unsupported version operator {op!r}")
    rc = dpkg_version_compare(have, want)
    return {
        "eq": rc == 0,
        "ge": rc >= 0,
        "le": rc <= 0,
        "gt": rc > 0,
        "lt": rc < 0,
    }[norm]


# --------------------------------------------------------------------------------------
# Debian control files
# --------------------------------------------------------------------------------------


def parse_control(text: str) -> dict[str, str]:
    """Parse one control stanza into ``{field: value}``, preserving file order.

    Multi-line values keep their continuation lines joined with ``\\n``; a lone
    ``.`` continuation (Debian's way of encoding a blank line) becomes ``""``.
    """
    fields: dict[str, str] = {}
    current: str | None = None
    lines: dict[str, list[str]] = {}
    for raw in text.splitlines():
        if not raw.strip():
            # A blank line terminates a stanza; callers pass one stanza at a time,
            # so trailing blank lines are simply ignored.
            continue
        if raw[0] in " \t":
            if current is None:
                raise ControlError("continuation line before any field")
            cont = raw[1:]
            lines[current].append("" if cont == "." else cont)
            continue
        key, sep, value = raw.partition(":")
        if not sep:
            raise ControlError(f"malformed control line: {raw!r}")
        key = key.strip()
        if not key:
            raise ControlError(f"empty field name in line: {raw!r}")
        if key in fields:
            raise ControlError(f"duplicate control field: {key}")
        lines[key] = [value.strip()] if value.strip() else []
        fields[key] = ""
        current = key
    for key, value_lines in lines.items():
        fields[key] = "\n".join(value_lines)
    return fields


def parse_stanzas(text: str) -> list[dict[str, str]]:
    """Split a Packages index into stanzas and parse each one."""
    stanzas: list[dict[str, str]] = []
    for block in text.replace("\r\n", "\n").split("\n\n"):
        if block.strip():
            stanzas.append(parse_control(block))
    return stanzas


def render_field(name: str, value: str) -> str:
    """Render a control field, indenting continuation lines (Description rules)."""
    parts = value.split("\n")
    out = [f"{name}: {parts[0]}".rstrip()]
    for line in parts[1:]:
        out.append(" " + (line if line.strip() else "."))
    return "\n".join(out)


def render_control(fields: dict[str, str], order: list[str] | None = None) -> str:
    """Render an ordered control stanza (``order`` defaults to dict order)."""
    keys = order if order is not None else list(fields)
    return "\n".join(render_field(k, fields[k]) for k in keys if k in fields) + "\n"


# --------------------------------------------------------------------------------------
# .deb inspection
# --------------------------------------------------------------------------------------


def require_tool(name: str) -> str:
    """Return the absolute path of a required host tool or raise a clear error."""
    path = shutil.which(name)
    if not path:
        raise PkgError(
            f"required tool {name!r} not found in PATH "
            f"(install dpkg/dpkg-deb; macOS: brew install dpkg)"
        )
    return path


def deb_control(path: str) -> dict[str, str]:
    """Read a .deb's control file via ``dpkg-deb -f`` and parse it."""
    dpkg_deb = require_tool("dpkg-deb")
    proc = subprocess.run(
        [dpkg_deb, "-f", path], capture_output=True, text=True, check=False
    )
    if proc.returncode != 0:
        raise PkgError(f"dpkg-deb -f {path} failed: {proc.stderr.strip()}")
    return parse_control(proc.stdout)


def deb_data_files(path: str) -> list[tuple[str, int]]:
    """List ``(path, size)`` for every entry in a .deb's data archive."""
    dpkg_deb = require_tool("dpkg-deb")
    proc = subprocess.run(
        [dpkg_deb, "-c", path], capture_output=True, text=True, check=False
    )
    if proc.returncode != 0:
        raise PkgError(f"dpkg-deb -c {path} failed: {proc.stderr.strip()}")
    entries: list[tuple[str, int]] = []
    for line in proc.stdout.splitlines():
        # e.g. "-rwxr-xr-x root/root       123 2026-01-01 00:00 ./APPS/PONG.BIN"
        parts = line.split(None, 5)
        if len(parts) < 6:
            continue
        mode, _owner, size, _date, _time, name = parts
        if mode.startswith("d"):
            continue
        entries.append((name, int(size)))
    return entries


def deb_installed_size_kib(entries: list[tuple[str, int]]) -> int:
    """dpkg's Installed-Size definition: sum of per-file KiB, each rounded up."""
    return sum((size + 1023) // 1024 for _name, size in entries)


def repo_path_for(package: str, component: str) -> str:
    """Return the pool prefix for a package, following Debian's pool conventions.

    ``hobbyos-base`` -> ``pool/main/h/hobbyos-base``; ``libx11`` -> ``pool/main/libx/libx11``.
    """
    base = package[4:] if package.startswith("lib") else package
    prefix = base[:4] if package.startswith("lib") else base[0]
    return os.path.join("pool", component, prefix, package)
