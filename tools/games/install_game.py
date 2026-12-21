#!/usr/bin/env python3
"""Install a Steam game from the NAS library into the HobbyOS guest (T1.2).

Copies `steamapps/common/<installdir>` from --nas to the guest's Steam
library over HTTP (stage_server.py), installs a valid
`appmanifest_<appid>.acf` (StateFlags=4 when the source manifest is 6/38 and
all files were copied, keeping buildid/SizeOnDisk), registers the appid in
`libraryfolders.vdf`, fixes ownership via `sudo -n` inside the guest, and
verifies the installed launch binaries + file tree against
`evidence/games/inventory.json` and the NAS manifest.

Game files are copied byte-for-byte; nothing in the game tree is modified.

CLI
---
  python3 tools/games/install_game.py --appid 1169040 --nas /mnt/fast/games \
      [--inventory evidence/games/inventory.json] [--evidence DIR]
      [--dry-run] [--replace] [--force] [--vm 214]

Exit 0 only when the install and all verifications pass.
"""
import argparse
import hashlib
import json
import os
import re
import shutil
import socket
import subprocess
import sys
import time
import urllib.parse

HERE = os.path.dirname(os.path.abspath(__file__))
if HERE not in sys.path:
    sys.path.insert(0, HERE)

import run_game as rg  # noqa: E402
import stage_server  # noqa: E402

SCHEMA_INSTALL = "hobbyos-games-install-result-v1"


def parse_acf(path):
    text = open(path, "r", errors="replace").read()

    def g(key):
        m = re.search(r'"%s"\s+"([^"]*)"' % re.escape(key), text, re.I)
        return m.group(1) if m else ""

    return {
        "text": text,
        "appid": g("appid"),
        "name": g("name"),
        "installdir": g("installdir"),
        "StateFlags": g("StateFlags"),
        "buildid": g("buildid"),
        "SizeOnDisk": g("SizeOnDisk"),
    }


def transform_acf(text, source_state):
    """Set StateFlags 4 for source StateFlags 6/38, preserving everything else."""
    if source_state not in ("6", "38"):
        return text, source_state
    pat = re.compile(r'("StateFlags"\s+)"(\d+)"')
    m = pat.search(text)
    if not m:
        raise ValueError("StateFlags line not found in ACF")
    new_text = text[:m.start()] + m.group(1) + '"4"' + text[m.end():]
    return new_text, "4"


def detect_ws_ip(guest_url):
    host = urllib.parse.urlparse(guest_url).hostname or "192.168.0.160"
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect((host, 9))
        return s.getsockname()[0]
    finally:
        s.close()


def start_stage_server(nas, port=0, quiet=True):
    argv = [sys.executable, os.path.join(HERE, "stage_server.py"),
            "--root", nas, "--bind", "0.0.0.0", "--port", str(port)]
    if quiet:
        argv.append("--quiet")
    proc = subprocess.Popen(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    line = ""
    deadline = time.time() + 10
    while time.time() < deadline:
        line = proc.stdout.readline().strip()
        if line.startswith("stage_server:") or line.startswith("STAGE_SERVER_PORT="):
            break
        if proc.poll() is not None:
            err = proc.stderr.read() if proc.stderr else ""
            raise RuntimeError("stage_server exited rc=%s: %s" % (proc.returncode, err[-500:]))
    m = re.search(r"STAGE_SERVER_PORT=(\d+)", line)
    if not m:
        m = re.search(r":(\d+)\s", line + " ")
    if not m:
        proc.terminate()
        raise RuntimeError("cannot determine stage_server port from %r" % line)
    return proc, int(m.group(1))


# --------------------------------------------------------------------------
# guest-side installer script
# --------------------------------------------------------------------------
GUEST_INSTALL_PY = r'''#!/usr/bin/env python3
import hashlib, json, os, re, shutil, subprocess, sys, time

P = json.loads(__PARAMS__)
APPID = int(P["appid"])
INSTALLDIR = P["installdir"]
STEAMAPPS = "/home/hobby/.local/share/Steam/steamapps"
TARGET = os.path.join(STEAMAPPS, "common", INSTALLDIR)
ACF_PATH = os.path.join(STEAMAPPS, "appmanifest_%d.acf" % APPID)
LF_PATH = os.path.join(STEAMAPPS, "libraryfolders.vdf")
RESULT_PATH = P["result_path"]
ERRORS = []

def log(msg):
    print("[%s] %s" % (time.strftime("%H:%M:%S"), msg), flush=True)

def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            b = f.read(1024 * 1024)
            if not b:
                break
            h.update(b)
    return h.hexdigest()

def tree_digest(path):
    # HobbyOS guest Python 3.13 segfaults when sorting/keeping ~71k path
    # strings in a list (seen on BLEACH, 71,277 files), so hash with the
    # system find/awk/sort/sha256sum pipeline and only walk for counters.
    if not os.path.isdir(path):
        return {"files": 0, "entries": 0, "bytes": 0,
                "digest": hashlib.sha256(b"").hexdigest()}
    env = dict(os.environ)
    env["TD_PATH"] = path
    env["LC_ALL"] = "C"
    sh = ("cd \"$TD_PATH\" || exit 2\n"
          "find . -mindepth 1 \\( -type f -o -type l \\) "
          "-printf '%y\\t%P\\t%s\\t%l\\n' | "
          "awk -F'\\t' '$1==\"f\"{print \"F\\t\"$2\"\\t\"$3} "
          "$1==\"l\"{print \"L\\t\"$2\"\\t\"$4}' | "
          "LC_ALL=C sort | sha256sum")
    p = subprocess.run(["bash", "-c", sh], env=env, capture_output=True,
                       text=True, check=True)
    digest = p.stdout.split()[0]
    files = 0
    entries = 0
    total = 0
    for dp, dns, fns in os.walk(path, followlinks=False):
        for name in dns + fns:
            full = os.path.join(dp, name)
            if os.path.islink(full):
                entries += 1
            elif os.path.isfile(full):
                entries += 1
                files += 1
                total += os.lstat(full).st_size
    return {"files": files, "entries": entries, "bytes": total,
            "digest": digest}

def run(cmd, timeout=None, check=False):
    log("$ " + (cmd if isinstance(cmd, str) else " ".join(cmd)))
    p = subprocess.run(cmd, shell=isinstance(cmd, str), capture_output=True, text=True,
                       timeout=timeout)
    out = (p.stdout + p.stderr).strip()
    if out:
        log(out[-4000:])
    if check and p.returncode != 0:
        raise RuntimeError("command failed rc=%d: %s" % (p.returncode, cmd))
    return p

def parse_acf(path):
    txt = open(path, errors="replace").read()
    def g(k):
        m = re.search(r'"%s"\s+"([^"]*)"' % re.escape(k), txt, re.I)
        return m.group(1) if m else ""
    return {"appid": g("appid"), "name": g("name"), "installdir": g("installdir"),
            "StateFlags": g("StateFlags"), "buildid": g("buildid"),
            "SizeOnDisk": g("SizeOnDisk")}

def find_apps_block(text, path_value):
    """Locate the 'apps' { ... } block of the library entry whose path matches."""
    # find each occurrence of "path" "value"
    for m in re.finditer(r'"path"\s+"([^"]*)"', text):
        if m.group(1) != path_value:
            continue
        # scan backward to enclosing '{' of the library entry
        depth = 0
        start = None
        for i in range(m.start(), -1, -1):
            ch = text[i]
            if ch == '}':
                depth += 1
            elif ch == '{':
                if depth == 0:
                    start = i
                    break
                depth -= 1
        if start is None:
            continue
        # find matching closing brace for entry
        depth = 0
        end = None
        for i in range(start, len(text)):
            ch = text[i]
            if ch == '{':
                depth += 1
            elif ch == '}':
                depth -= 1
                if depth == 0:
                    end = i
                    break
        if end is None:
            continue
        entry = text[start:end + 1]
        # find "apps" inside entry
        am = re.search(r'"apps"\s*\{', entry)
        if not am:
            return None
        abs_start = start + am.end() - 1  # at '{'
        depth = 0
        abs_end = None
        for i in range(abs_start, len(text)):
            ch = text[i]
            if ch == '{':
                depth += 1
            elif ch == '}':
                depth -= 1
                if depth == 0:
                    abs_end = i
                    break
        if abs_end is None:
            return None
        return abs_start, abs_end
    return None

def update_libraryfolders(path, appid, size):
    steam_root = "/home/hobby/.local/share/Steam"
    if not os.path.isfile(path):
        text = ('"libraryfolders"\n{\n\t"0"\n\t{\n\t\t"path"\t\t"%s"\n'
                '\t\t"apps"\n\t\t{\n\t\t}\n\t}\n}\n') % steam_root
    else:
        text = open(path, errors="replace").read()
    before = hashlib.sha256(text.encode("utf-8", "replace")).hexdigest()
    block = find_apps_block(text, steam_root)
    if block is None:
        # append a new numbered library entry
        nums = [int(x) for x in re.findall(r'^\s*"(\d+)"\s*$', text, re.M)]
        idx = max(nums) + 1 if nums else 0
        entry = ('\t"%d"\n\t{\n\t\t"path"\t\t"%s"\n\t\t"apps"\n\t\t{\n'
                 '\t\t\t"%d"\t\t"%d"\n\t\t}\n\t}\n') % (idx, steam_root, appid, size)
        pos = text.rfind('}')
        if pos < 0:
            raise RuntimeError("malformed libraryfolders.vdf")
        # insert before the final outer closing brace
        text = text[:pos] + entry + text[pos:]
    else:
        bs, be = block
        body = text[bs + 1:be]
        line_re = re.compile(r'(?m)^(\s*)"%d"(\s*)"[^"]*"' % appid)
        if line_re.search(body):
            body = line_re.sub(lambda m: '%s"%d"%s"%d"' % (m.group(1), appid, m.group(2), size), body, count=1)
        else:
            # derive indent from existing lines or default to three tabs
            m_ind = re.search(r'(?m)^(\s*)"\d+"', body)
            indent = m_ind.group(1) if m_ind else "\t\t\t"
            if body and not body.endswith("\n"):
                body += "\n"
            body = body + '%s"%d"\t\t"%d"\n' % (indent, appid, size)
        text = text[:bs + 1] + body + text[be:]
    after = hashlib.sha256(text.encode("utf-8", "replace")).hexdigest()
    tmp = path + ".hobbyos-tmp"
    with open(tmp, "w") as f:
        f.write(text)
    os.chmod(tmp, 0o644)
    os.replace(tmp, path)
    return {"changed": before != after, "sha256_before": before, "sha256_after": after,
            "has_appid": ('"%d"' % appid) in text}

result = {
    "schema": "hobbyos-games-install-guest-v1",
    "ok": False,
    "appid": APPID,
    "installdir": INSTALLDIR,
    "stages": {},
    "errors": ERRORS,
}
try:
    os.makedirs(os.path.join(STEAMAPPS, "common"), exist_ok=True)
    expected = P["expected_digest"]
    already = False
    existing = None
    if os.path.exists(TARGET):
        existing = tree_digest(TARGET)
        if existing.get("digest") == expected["digest"] and existing.get("files") == expected["files"] and existing.get("bytes") == expected["bytes"]:
            already = True
            log("target already matches expected tree; skipping download")
        else:
            if not P.get("replace"):
                raise RuntimeError("target %s exists with different content (%s); pass --replace" % (TARGET, existing))
            log("removing existing mismatched target %s" % TARGET)
            run(["sudo", "-n", "rm", "-rf", TARGET], check=True)
    result["already_installed"] = already
    result["existing_before"] = existing
    if not already:
        t0 = time.time()
        url = P["tar_url"]
        cmd = "set -o pipefail; curl -fsS %s | tar -xf - -C %s" % (
            "'" + url.replace("'", "'\\''") + "'", "'" + STEAMAPPS + "'")
        log("downloading %s" % url)
        p = run(cmd, check=False)
        if p.returncode != 0:
            raise RuntimeError("tar extraction failed rc=%d" % p.returncode)
        result["stages"]["download_extract_s"] = round(time.time() - t0, 2)
    # manifest
    t0 = time.time()
    tmp_acf = "/tmp/hgos-acf-%d.tmp" % APPID
    p = run(["curl", "-fsS", "-o", tmp_acf, P["acf_url"]])
    if p.returncode != 0:
        raise RuntimeError("manifest download failed rc=%d" % p.returncode)
    got = sha256_file(tmp_acf)
    result["stages"]["acf_source_sha256"] = got
    if got != P["expected_source_acf_sha256"]:
        raise RuntimeError("source manifest sha256 mismatch: got %s want %s" % (
            got, P["expected_source_acf_sha256"]))
    text = open(tmp_acf, errors="replace").read()
    if P["source_stateflags"] in ("6", "38"):
        text = re.sub(r'("StateFlags"\s+)"(\d+)"',
                      lambda m: m.group(1) + ('"4"' if m.group(2) in ("6", "38") else m.group(0)),
                      text, count=1)
    staged_sha = hashlib.sha256(text.encode("utf-8")).hexdigest()
    result["stages"]["acf_staged_sha256"] = staged_sha
    if staged_sha != P["expected_acf_sha256"]:
        raise RuntimeError("staged manifest sha256 mismatch: got %s want %s" % (
            staged_sha, P["expected_acf_sha256"]))
    tmp_dst = ACF_PATH + ".hobbyos-tmp"
    with open(tmp_dst, "w") as f:
        f.write(text)
    os.chmod(tmp_dst, 0o644)
    os.replace(tmp_dst, ACF_PATH)
    os.unlink(tmp_acf)
    result["stages"]["acf_install_s"] = round(time.time() - t0, 2)
    # libraryfolders
    result["libraryfolders"] = update_libraryfolders(LF_PATH, APPID, int(P["size_bytes"]))
    # ownership
    p = run(["sudo", "-n", "chown", "-R", "hobby:hobby", TARGET, ACF_PATH, LF_PATH])
    result["chown_rc"] = p.returncode
    if p.returncode != 0:
        raise RuntimeError("chown failed rc=%d" % p.returncode)
    # verification
    content = tree_digest(TARGET)
    result["content"] = content
    if content["digest"] != expected["digest"] or content["files"] != expected["files"] or content["bytes"] != expected["bytes"]:
        raise RuntimeError("installed content mismatch: %s vs expected %s" % (content, expected))
    exes = []
    for ex in P.get("exes", []):
        path = os.path.join(TARGET, ex["path"])
        rec = {"path": ex["path"], "exists": os.path.isfile(path)}
        if rec["exists"]:
            rec["sha256"] = sha256_file(path)
            rec["size"] = os.path.getsize(path)
            rec["executable"] = os.access(path, os.X_OK)
        rec["expected_sha256"] = ex.get("sha256")
        rec["match"] = rec.get("sha256") == ex.get("sha256")
        exes.append(rec)
        if not rec["match"]:
            raise RuntimeError("launch binary hash mismatch for %s: %s" % (ex["path"], rec.get("sha256")))
    result["exes"] = exes
    af = parse_acf(ACF_PATH)
    result["acf"] = af
    result["acf_sha256"] = sha256_file(ACF_PATH)
    if af["appid"] != str(APPID) or af["installdir"] != INSTALLDIR:
        raise RuntimeError("installed acf fields mismatch: %s" % af)
    if af["StateFlags"] != "4":
        raise RuntimeError("installed acf StateFlags=%s (expected 4)" % af["StateFlags"])
    if af["buildid"] != P["expected_buildid"] or af["SizeOnDisk"] != P["expected_size_str"]:
        raise RuntimeError("installed acf buildid/SizeOnDisk mismatch: %s" % af)
    st = os.stat(TARGET)
    result["owner_target"] = "%d:%d" % (st.st_uid, st.st_gid)
    st = os.stat(ACF_PATH)
    result["owner_acf"] = "%d:%d" % (st.st_uid, st.st_gid)
    if result["owner_target"] != "1000:1000" or result["owner_acf"] != "1000:1000":
        raise RuntimeError("ownership not hobby:hobby: target=%s acf=%s" % (
            result["owner_target"], result["owner_acf"]))
    result["ok"] = True
    log("INSTALL OK")
except Exception as e:
    ERRORS.append(str(e))
    log("INSTALL FAILED: %s" % e)
finally:
    try:
        with open(RESULT_PATH, "w") as f:
            json.dump(result, f, indent=2, sort_keys=True)
    except Exception as e:
        print("cannot write result: %s" % e)
sys.exit(0 if result["ok"] else 1)
'''


def _guest_install_script(params):
    return GUEST_INSTALL_PY.replace("__PARAMS__", repr(json.dumps(params)))


def _fail_result(errors, manifest=None, extra=None):
    r = {"ok": False, "errors": errors, "schema": SCHEMA_INSTALL}
    if manifest is not None:
        r["manifest"] = manifest
    if extra:
        r.update(extra)
    return r


def install_app(appid, nas=rg.DEFAULT_NAS, inventory_path=rg.DEFAULT_INVENTORY,
                evidence_dir=None, vm="214", c2_host=rg.DEFAULT_C2,
                guest_url=rg.DEFAULT_GUEST_URL, replace=False, force=False,
                timeout=7200, port=0, ws_ip="", dry_run=False, progress=True):
    """Install one app from the NAS library into the HobbyOS guest.

    Returns a dict {ok, errors, manifest, ...}; writes manifest.json into
    evidence_dir when given. Never modifies game files.
    """
    app = rg.resolve_app(inventory_path, appid)
    appid_i = int(app["appid"])
    nas = os.path.abspath(nas)
    sa = os.path.join(nas, "steamapps")
    manifest_path = os.path.join(sa, "appmanifest_%d.acf" % appid_i)
    source_dir = os.path.join(sa, "common", app.get("installdir", ""))
    errors = []
    if not os.path.isdir(sa):
        return _fail_result(["NAS steamapps directory not found: %s" % sa])
    if not os.path.isfile(manifest_path):
        return _fail_result(["NAS manifest not found: %s" % manifest_path])
    if not os.path.isdir(source_dir):
        return _fail_result(["NAS game directory not found: %s" % source_dir])
    acf = parse_acf(manifest_path)
    if acf["appid"] != str(appid_i):
        return _fail_result(["manifest appid %s != %s" % (acf["appid"], appid_i)])
    if acf["installdir"] != app.get("installdir"):
        return _fail_result(["manifest installdir %r != inventory %r" % (
            acf["installdir"], app.get("installdir"))])
    try:
        source_state = str(int(acf["StateFlags"]))
    except ValueError:
        return _fail_result(["unparseable StateFlags in source manifest: %r" % acf["StateFlags"]])
    if source_state not in ("4", "6", "38") and not force:
        return _fail_result(["unexpected source StateFlags=%s (expected 4/6/38; use --force to override)"
                             % source_state])

    # 1. verify source manifest hash against inventory
    src_manifest_sha = rg.sha256_file(manifest_path)
    if src_manifest_sha != app.get("manifest_sha256"):
        msg = "source manifest sha256 %s != inventory %s (stale inventory? regenerate inventory.py)" % (
            src_manifest_sha, app.get("manifest_sha256"))
        if not force:
            return _fail_result([msg])
        errors.append("warning: " + msg)

    # 2. verify source launch binaries against inventory
    exes = []
    for ex in app.get("exes", []):
        if not ex.get("exists"):
            continue
        p = os.path.join(source_dir, ex["path"])
        rec = {"path": ex["path"], "exists": os.path.isfile(p),
               "expected_sha256": ex.get("sha256")}
        if rec["exists"]:
            rec["sha256"] = rg.sha256_file(p)
            rec["size"] = os.path.getsize(p)
        rec["match"] = rec.get("sha256") == ex.get("sha256")
        exes.append(rec)
        if not rec["match"]:
            msg = "source launch binary hash mismatch for %s: %s != %s" % (
                ex["path"], rec.get("sha256"), ex.get("sha256"))
            if not force:
                return _fail_result([msg] + errors)
            errors.append("warning: " + msg)

    # 3. stage ACF transformation
    try:
        staged_text, staged_state = transform_acf(acf["text"], source_state)
    except Exception as e:
        return _fail_result(["ACF transform failed: %s" % e])
    staged_manifest_sha = rg.sha256_text(staged_text)

    # 4. source tree digest (metadata only)
    if progress:
        print("install_game: scanning source tree %s" % source_dir, file=sys.stderr)
    src_digest = rg.tree_digest(source_dir)
    manifest = {
        "schema": rg.SCHEMA_MANIFEST,
        "appid": appid_i,
        "name": app.get("name", acf["name"]),
        "track": app.get("track", ""),
        "installdir": app.get("installdir"),
        "buildid": app.get("buildid", acf["buildid"]),
        "size_bytes": int(app.get("size_bytes", 0)),
        "stateflags": {"source": source_state, "staged": staged_state},
        "manifest_source_sha256": src_manifest_sha,
        "manifest_staged_sha256": staged_manifest_sha,
        "inventory_manifest_sha256": app.get("manifest_sha256"),
        "manifest_matches_inventory": src_manifest_sha == app.get("manifest_sha256"),
        "acf_stateflags_rewritten": source_state != staged_state,
        "exes": exes,
        "content": {
            "source_files": src_digest["files"],
            "source_entries": src_digest["entries"],
            "source_bytes": src_digest["bytes"],
            "source_digest": src_digest["digest"],
            "size_matches_inventory": src_digest["bytes"] == int(app.get("size_bytes", 0)),
        },
        "source": {"nas": nas, "manifest": manifest_path, "dir": source_dir},
        "guest": {
            "steamapps": "/home/hobby/.local/share/Steam/steamapps",
            "target": "/home/hobby/.local/share/Steam/steamapps/common/%s" % app["installdir"],
            "acf": "/home/hobby/.local/share/Steam/steamapps/appmanifest_%d.acf" % appid_i,
        },
        "inventory_path": os.path.abspath(inventory_path),
        "generated_at": rg.utc_now(),
    }
    if dry_run:
        manifest["dry_run"] = True
        return {"ok": True, "dry_run": True, "manifest": manifest, "errors": errors}

    # 5. start stage server
    proc = None
    try:
        proc, srv_port = start_stage_server(nas, port=port, quiet=True)
    except Exception as e:
        return _fail_result(["cannot start stage_server: %s" % e], manifest)
    if not ws_ip:
        ws_ip = detect_ws_ip(guest_url)
    base = "http://%s:%d" % (ws_ip, srv_port)
    rel_common = "common/%s" % app["installdir"]
    tar_url = "%s/tar?rel=%s" % (base, urllib.parse.quote(rel_common, safe="/"))
    acf_url = "%s/file?rel=%s" % (base, urllib.parse.quote(
        "steamapps/appmanifest_%d.acf" % appid_i, safe="/"))
    manifest["staging"] = {"ws_ip": ws_ip, "port": srv_port, "base_url": base,
                           "tar_url": tar_url, "acf_url": acf_url}
    guest = rg.Guest(guest_url)
    guest_exes = [{"path": e["path"], "sha256": e.get("sha256")} for e in app.get("exes", [])
                  if e.get("exists") and e.get("sha256")]
    tag = "install-%d" % appid_i
    result_path = "/tmp/hgos-install-%d-result.json" % appid_i
    log_path = "/tmp/hgos-%s.log" % tag
    params = {
        "appid": appid_i,
        "installdir": app["installdir"],
        "tar_url": tar_url,
        "acf_url": acf_url,
        "expected_source_acf_sha256": src_manifest_sha,
        "source_stateflags": source_state,
        "expected_acf_sha256": staged_manifest_sha,
        "expected_digest": {"files": src_digest["files"], "bytes": src_digest["bytes"],
                            "digest": src_digest["digest"]},
        "exes": guest_exes,
        "buildid": str(app.get("buildid", acf["buildid"])),
        "expected_buildid": str(app.get("buildid", acf["buildid"])),
        "size_bytes": int(app.get("size_bytes", 0)),
        "expected_size_str": str(app.get("size_bytes", 0)),
        "replace": bool(replace or force),
        "result_path": result_path,
    }
    script = _guest_install_script(params)
    t0 = time.time()
    if progress:
        print("install_game: staging via %s -> guest %s" % (base, manifest["guest"]["target"]),
              file=sys.stderr)
    try:
        guest.start_job(tag, script, interpreter="python3")
    except Exception as e:
        proc.terminate()
        return _fail_result(["cannot start guest install job: %s" % e], manifest)
    last_note = None
    gres = None
    try:
        while True:
            elapsed = time.time() - t0
            if elapsed > timeout:
                return _fail_result(["install timed out after %ss" % timeout], manifest,
                                    extra={"log_tail": _tail(guest, log_path)})
            st = guest.job_status(tag)
            if progress and (last_note != st["state"] or int(elapsed) % 15 == 0):
                print("install_game: guest job %s log=%dB elapsed=%.0fs" % (
                    st["state"], st["log_bytes"], elapsed), file=sys.stderr)
                last_note = st["state"]
            if st["state"] == "DONE":
                break
            if st["state"] == "DEAD":
                return _fail_result(["guest install job died without result"], manifest,
                                    extra={"log_tail": _tail(guest, log_path)})
            time.sleep(2.0)
        rc = guest.job_rc(tag)
        raw = guest.read_guest_file(result_path, 100000)
        try:
            gres = json.loads(raw[raw.index("{"):raw.rindex("}") + 1])
        except Exception as e:
            return _fail_result(["cannot parse guest result (%s): %s" % (e, raw[-400:])], manifest,
                                extra={"log_tail": _tail(guest, log_path)})
        log_tail = _tail(guest, log_path)
        manifest["guest_result"] = gres
        manifest["duration_s"] = round(elapsed, 2)
        if evidence_dir:
            os.makedirs(evidence_dir, exist_ok=True)
            with open(os.path.join(evidence_dir, "install.log"), "w", encoding="utf-8") as f:
                f.write(log_tail)
            manifest["evidence_files"] = {}
            for fn in sorted(os.listdir(evidence_dir)):
                p = os.path.join(evidence_dir, fn)
                if os.path.isfile(p) and fn != "manifest.json":
                    manifest["evidence_files"][fn] = rg.sha256_file(p)
            rg.write_json(os.path.join(evidence_dir, "manifest.json"), manifest)
        ok = bool(gres.get("ok")) and rc == 0
        if not ok:
            errs = list(gres.get("errors") or [])
            if not errs:
                errs = ["guest install failed rc=%s" % rc]
            return _fail_result(errors + errs, manifest,
                                extra={"guest_result": gres, "log_tail": log_tail})
        return {"ok": True, "dry_run": False, "manifest": manifest, "guest_result": gres,
                "errors": errors, "log_tail": log_tail}
    finally:
        if proc:
            try:
                proc.terminate()
                proc.wait(timeout=5)
            except Exception:
                try:
                    proc.kill()
                except Exception:
                    pass


def _tail(guest, path, max_bytes=12000):
    try:
        return guest.read_guest_file(path, max_bytes)
    except Exception as e:
        return "cannot read %s: %s" % (path, e)


def main(argv=None):
    ap = argparse.ArgumentParser(description="Install a Steam game from NAS into HobbyOS")
    ap.add_argument("--appid", required=True)
    ap.add_argument("--nas", default=rg.DEFAULT_NAS)
    ap.add_argument("--inventory", default=rg.DEFAULT_INVENTORY)
    ap.add_argument("--evidence", default="")
    ap.add_argument("--vm", default="214")
    ap.add_argument("--c2-host", dest="c2_host", default=rg.DEFAULT_C2)
    ap.add_argument("--guest-url", dest="guest_url", default=rg.DEFAULT_GUEST_URL)
    ap.add_argument("--replace", action="store_true")
    ap.add_argument("--force", action="store_true")
    ap.add_argument("--timeout", type=float, default=7200.0)
    ap.add_argument("--port", type=int, default=0)
    ap.add_argument("--ws-ip", dest="ws_ip", default="")
    ap.add_argument("--dry-run", action="store_true")
    args = ap.parse_args(argv)
    res = install_app(
        appid=args.appid, nas=args.nas, inventory_path=args.inventory,
        evidence_dir=args.evidence or None, vm=args.vm, c2_host=args.c2_host,
        guest_url=args.guest_url, replace=args.replace, force=args.force,
        timeout=args.timeout, port=args.port, ws_ip=args.ws_ip, dry_run=args.dry_run)
    summary = {k: res.get(k) for k in ("ok", "dry_run", "errors")}
    if res.get("guest_result"):
        gr = res["guest_result"]
        summary["guest"] = {k: gr.get(k) for k in
                            ("ok", "already_installed", "content", "exes", "acf",
                             "libraryfolders", "stages", "owner_target", "owner_acf")}
    if res.get("manifest"):
        m = res["manifest"]
        summary["manifest"] = m
        summary["manifest_guest"] = m.get("guest")
    print(json.dumps(summary, indent=2, sort_keys=True))
    return 0 if res.get("ok") else 1


if __name__ == "__main__":
    sys.exit(main())
