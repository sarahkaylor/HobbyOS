#!/usr/bin/env bash
# tools/games/gate_all.sh — HobbyOS Steam-games acceptance matrix (T5.1 / F3).
#
# Usage:
#   bash tools/games/gate_all.sh --nas /mnt/fast/games \
#       --out evidence/games/acceptance.json \
#       [--inventory evidence/games/inventory.json] \
#       [--evidence-root evidence/games]
#
# Reads the F1 inventory and every evidence/games/<appid>/<UTC>/verdict.json,
# validates the F2 bundle and phase results, writes acceptance.json plus a
# markdown 24-row matrix (acceptance.md next to --out), and exits 0 ONLY when
# all 24 games have a validated PASS or BLOCKED (external) verdict.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"

NAS=""
OUT=""
INVENTORY="$REPO_ROOT/evidence/games/inventory.json"
EVIDENCE_ROOT="$REPO_ROOT/evidence/games"

while [ "$#" -gt 0 ]; do
  case "$1" in
    --nas) [ "$#" -ge 2 ] || { echo "gate_all.sh: --nas requires a value" >&2; exit 2; }; NAS="$2"; shift 2 ;;
    --out) [ "$#" -ge 2 ] || { echo "gate_all.sh: --out requires a value" >&2; exit 2; }; OUT="$2"; shift 2 ;;
    --inventory) [ "$#" -ge 2 ] || { echo "gate_all.sh: --inventory requires a value" >&2; exit 2; }; INVENTORY="$2"; shift 2 ;;
    --evidence-root) [ "$#" -ge 2 ] || { echo "gate_all.sh: --evidence-root requires a value" >&2; exit 2; }; EVIDENCE_ROOT="$2"; shift 2 ;;
    -h|--help) sed -n '2,14p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) echo "gate_all.sh: unknown argument: $1" >&2; exit 2 ;;
  esac
done
if [ -z "$NAS" ] || [ -z "$OUT" ]; then
  echo "gate_all.sh: --nas <path> and --out <file> are required" >&2
  exit 2
fi

python3 - "$REPO_ROOT" "$NAS" "$OUT" "$INVENTORY" "$EVIDENCE_ROOT" <<'PYEOF'
import datetime, glob, hashlib, json, os, re, sys

repo, nas, out_path, inv_path, ev_root = sys.argv[1:6]
nas = os.path.abspath(nas)
out_path = os.path.abspath(out_path)
inv_path = os.path.abspath(inv_path)
ev_root = os.path.abspath(ev_root)

def utc_now():
    return datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")

def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            b = f.read(1024 * 1024)
            if not b:
                break
            h.update(b)
    return h.hexdigest()

def load_json(path):
    try:
        with open(path, "r", encoding="utf-8") as f:
            return json.load(f)
    except Exception:
        return None

if not os.path.isfile(inv_path):
    print("gate_all.sh: inventory not found: %s (run tools/games/inventory.py)" % inv_path, file=sys.stderr)
    sys.exit(2)
inv = load_json(inv_path) or {}
apps = inv.get("apps") or []
games = [a for a in apps if not a.get("is_tool")]
tools = [a for a in apps if a.get("is_tool")]
counts_inv = inv.get("counts") or {}

# ---- NAS / inventory verification (manifests hashed; dirs checked) -------
nas_errors = []
checked_manifests = 0
if not os.path.isdir(nas):
    nas_errors.append("NAS path not found: %s" % nas)
else:
    sa = os.path.join(nas, "steamapps")
    if not os.path.isdir(sa):
        nas_errors.append("NAS steamapps not found: %s" % sa)
    for a in apps:
        mp = os.path.join(sa, "appmanifest_%s.acf" % a.get("appid"))
        if not os.path.isfile(mp):
            nas_errors.append("missing manifest %s" % mp)
            continue
        checked_manifests += 1
        want = a.get("manifest_sha256")
        if want:
            got = sha256_file(mp)
            if got != want:
                nas_errors.append("manifest sha256 mismatch appid %s: %s != %s" % (
                    a.get("appid"), got[:16], want[:16]))
        gd = os.path.join(sa, "common", a.get("installdir", ""))
        if not os.path.isdir(gd):
            nas_errors.append("missing game dir appid %s: %s" % (a.get("appid"), gd))
if len(games) != 24 or len(tools) != 6 or len(apps) != 30:
    nas_errors.append("inventory counts unexpected: %d apps = %d games + %d tools (want 30 = 24 + 6)" % (
        len(apps), len(games), len(tools)))

REQUIRED_FILES = ["verdict.json", "serial.log", "commands.log", "replay.jsonl",
                  "manifest.json", "screenshots.md", "audio.txt", "perf.json", "e2fsck.txt"]

def rel_ev(path):
    try:
        r = os.path.relpath(path, repo)
        return r if not r.startswith("..") else path
    except Exception:
        return path

def find_evidence_dir(appid):
    base = os.path.join(ev_root, str(appid))
    if not os.path.isdir(base):
        return None
    subs = [os.path.join(base, d) for d in sorted(os.listdir(base))
            if os.path.isdir(os.path.join(base, d))]
    # newest timestamped dir with verdict.json first
    for d in sorted(subs, reverse=True):
        if os.path.isfile(os.path.join(d, "verdict.json")):
            return d
    if os.path.isfile(os.path.join(base, "verdict.json")):
        return base
    return None

def file_exists_ref(evdir, ref):
    if not ref:
        return False
    for cand in (os.path.join(evdir, ref), os.path.join(repo, ref), ref):
        if os.path.isfile(cand) and os.path.getsize(cand) > 0:
            return True
    return False

def png_files(evdir):
    return sorted(f for f in os.listdir(evdir) if f.lower().endswith(".png"))

def phase_status(verdict, name):
    ph = (verdict.get("phases") or {}).get(name) or {}
    return ph.get("status") or "NOT_RUN"

def validate_pass(evdir, v, row_notes):
    issues = []
    missing = [f for f in REQUIRED_FILES if not os.path.isfile(os.path.join(evdir, f))]
    if missing:
        issues.append("missing required evidence files: " + ",".join(missing))
    pngs = png_files(evdir)
    if not pngs:
        issues.append("no PNG screenshots")
    for p in ("install", "launch", "play", "save"):
        st = phase_status(v, p)
        if st != "PASS":
            issues.append("phase %s status=%s (need PASS)" % (p, st))
    # phase-specific evidence assertions
    la = ((v.get("phases") or {}).get("launch") or {}).get("checks") or {}
    if not la.get("screenshot_nonblack"):
        issues.append("launch: screenshot_nonblack is not true")
    if not la.get("process_alive"):
        issues.append("launch: process_alive is not true")
    if not la.get("serial_clean"):
        issues.append("launch: serial scan not clean")
    if not os.path.isfile(os.path.join(evdir, "00_launch.png")):
        issues.append("missing 00_launch.png")
    pl = ((v.get("phases") or {}).get("play") or {}).get("checks") or {}
    if not pl.get("two_distinct_screenshots"):
        issues.append("play: fewer than 2 distinct screenshots")
    try:
        if float(pl.get("duration_actual_s") or 0) < 300.0:
            issues.append("play: duration %.1fs < 300s" % float(pl.get("duration_actual_s") or 0))
    except Exception:
        issues.append("play: duration_actual_s missing")
    if pl.get("short_play"):
        issues.append("play: marked short_play/smoke only")
    if not pl.get("process_alive_end"):
        issues.append("play: process not alive at end")
    if not pl.get("serial_clean"):
        issues.append("play: serial scan not clean")
    sv = ((v.get("phases") or {}).get("save") or {}).get("checks") or {}
    sp = sv.get("save_persistence") or {}
    if not sp.get("all_present"):
        issues.append("save: save_persistence.all_present is not true")
    fs = sv.get("e2fsck") or {}
    if not (fs.get("ok") is True and fs.get("rc") == 0):
        issues.append("save: e2fsck rc=%s ok=%s (need 0/true)" % (fs.get("rc"), fs.get("ok")))
    if not sv.get("relaunch_screenshot_nonblack"):
        issues.append("save: relaunch screenshot not non-black")
    if not sv.get("content_intact"):
        issues.append("save: content_intact not true")
    if not sv.get("serial_clean"):
        issues.append("save: serial scan not clean")
    # e2fsck.txt must record exit code 0
    try:
        et = open(os.path.join(evdir, "e2fsck.txt"), errors="replace").read()
        if not re.search(r"exit_code:\s*0\b", et) and "FSCK_RC=0" not in et:
            issues.append("e2fsck.txt does not record exit code 0")
    except OSError:
        pass
    # screenshots.md must have at least one non-black entry
    try:
        sm = open(os.path.join(evdir, "screenshots.md"), errors="replace").read()
        if "not_black: true" not in sm and "not_black: True" not in sm:
            issues.append("screenshots.md has no not_black: true entry")
    except OSError:
        pass
    return issues

def validate_blocked(evdir, v, row_notes):
    issues = []
    blockers = v.get("blockers") or []
    external = [b for b in blockers if isinstance(b, dict) and b.get("type") == "external"]
    if not external:
        issues.append("BLOCKED (external) without an external blocker entry")
    for b in external:
        if not b.get("reason"):
            issues.append("blocker missing reason")
        if not b.get("retest_trigger"):
            issues.append("blocker missing retest_trigger")
        if not file_exists_ref(evdir, b.get("evidence", "")):
            issues.append("blocker evidence file missing: %s" % b.get("evidence"))
    # raw evidence in the bundle
    if not os.path.isfile(os.path.join(evdir, "serial.log")):
        issues.append("missing serial.log")
    if not png_files(evdir):
        issues.append("no PNG screenshots in blocked bundle")
    if not os.path.isfile(os.path.join(evdir, "screenshots.md")):
        issues.append("missing screenshots.md")
    return issues

rows = []
cnt = {"pass": 0, "blocked_external": 0, "partial": 0, "incomplete": 0, "invalid": 0}

def audio_disposition(evdir):
    p = os.path.join(evdir, "audio.txt")
    if not os.path.isfile(p):
        return "MISSING"
    try:
        for line in open(p, errors="replace"):
            if line.lower().startswith("disposition:"):
                return line.split(":", 1)[1].strip()
    except OSError:
        pass
    return "UNPARSEABLE"

def perf_status(evdir):
    d = load_json(os.path.join(evdir, "perf.json"))
    if not isinstance(d, dict):
        return "MISSING"
    if isinstance(d.get("launch_to_first_frame_s"), (int, float)):
        return "PASS (%ss)" % d["launch_to_first_frame_s"]
    return "MISSING"

for a in sorted(games, key=lambda x: int(x.get("appid", 0))):
    appid = int(a.get("appid"))
    row = {
        "appid": appid,
        "title": a.get("name", ""),
        "track": a.get("track", ""),
        "evidence": None,
        "install": "NOT_RUN",
        "launch": "NOT_RUN",
        "visible": "NOT_RUN",
        "interactive": "NOT_RUN",
        "save": "NOT_RUN",
        "audio": "MISSING",
        "perf": "MISSING",
        "verdict": "INCOMPLETE",
        "issues": [],
        "notes": "",
    }
    evdir = find_evidence_dir(appid)
    if not evdir:
        row["issues"].append("no evidence directory/verdict.json")
        cnt["incomplete"] += 1
        rows.append(row)
        continue
    row["evidence"] = rel_ev(evdir)
    v = load_json(os.path.join(evdir, "verdict.json"))
    if not isinstance(v, dict):
        row["verdict"] = "INVALID"
        row["issues"].append("verdict.json unparseable")
        cnt["invalid"] += 1
        rows.append(row)
        continue
    row["install"] = phase_status(v, "install")
    row["launch"] = phase_status(v, "launch")
    la = ((v.get("phases") or {}).get("launch") or {}).get("checks") or {}
    row["visible"] = "PASS" if (row["launch"] == "PASS" and la.get("screenshot_nonblack")) else (
        "FAIL" if row["launch"] == "FAIL" else "NOT_RUN")
    row["interactive"] = phase_status(v, "play")
    row["save"] = phase_status(v, "save")
    row["audio"] = audio_disposition(evdir)
    row["perf"] = perf_status(evdir)
    declared = v.get("verdict") or "INCOMPLETE"
    if v.get("appid") != appid:
        row["issues"].append("verdict.json appid %s != %s" % (v.get("appid"), appid))
    if declared == "PASS":
        issues = validate_pass(evdir, v, row)
        if issues:
            row["verdict"] = "INVALID"
            row["issues"].extend(issues)
            cnt["invalid"] += 1
        else:
            row["verdict"] = "PASS"
            cnt["pass"] += 1
    elif declared == "BLOCKED (external)":
        issues = validate_blocked(evdir, v, row)
        if issues:
            row["verdict"] = "INVALID"
            row["issues"].extend(issues)
            cnt["invalid"] += 1
        else:
            row["verdict"] = "BLOCKED (external)"
            cnt["blocked_external"] += 1
            row["notes"] = "; ".join((b.get("reason") or "")[:160] for b in v.get("blockers", [])
                                     if isinstance(b, dict) and b.get("type") == "external")
    elif declared == "PARTIAL":
        row["verdict"] = "PARTIAL"
        cnt["partial"] += 1
    elif declared in ("INCOMPLETE", "NOT_RUN", None, ""):
        row["verdict"] = "INCOMPLETE"
        cnt["incomplete"] += 1
    else:
        row["verdict"] = "INVALID"
        row["issues"].append("unknown verdict value %r" % declared)
        cnt["invalid"] += 1
    # note the first failing detail if any
    if not row["notes"]:
        for p in ("install", "launch", "play", "save"):
            ph = (v.get("phases") or {}).get(p) or {}
            if ph.get("status") == "FAIL" and ph.get("detail"):
                row["notes"] = ("%s: %s" % (p, ph["detail"]))[:220]
                break
        if not row["notes"] and row["issues"]:
            row["notes"] = row["issues"][0][:220]
    rows.append(row)

accepted = cnt["pass"] + cnt["blocked_external"]
ok = (len(games) == 24 and accepted == 24 and cnt["invalid"] == 0 and cnt["partial"] == 0
      and cnt["incomplete"] == 0 and not nas_errors)
doc = {
    "schema": "hobbyos-games-acceptance-v1",
    "generated_at": utc_now(),
    "nas_root": nas,
    "evidence_root": rel_ev(ev_root),
    "inventory_path": rel_ev(inv_path),
    "inventory_counts": {"total": len(apps), "games": len(games), "tools": len(tools)},
    "nas_check": {"ok": not nas_errors, "checked_manifests": checked_manifests,
                  "errors": nas_errors},
    "counts": {
        "total": len(games),
        "pass": cnt["pass"],
        "blocked_external": cnt["blocked_external"],
        "partial": cnt["partial"],
        "incomplete": cnt["incomplete"],
        "invalid": cnt["invalid"],
        "accepted": accepted,
    },
    "ok": bool(ok),
    "rows": rows,
}
os.makedirs(os.path.dirname(out_path), exist_ok=True)
tmp = out_path + ".tmp"
with open(tmp, "w", encoding="utf-8") as f:
    json.dump(doc, f, indent=2, sort_keys=True)
    f.write("\n")
os.replace(tmp, out_path)

# markdown matrix
md_path = os.path.splitext(out_path)[0] + ".md"
lines = []
lines.append("# HobbyOS Steam games — acceptance matrix")
lines.append("")
lines.append("Generated: %s  " % doc["generated_at"])
lines.append("NAS: `%s`  " % nas)
lines.append("Inventory: `%s` (%d games + %d tools)  " % (
    doc["inventory_path"], len(games), len(tools)))
lines.append("Verdicts: **%d PASS**, **%d BLOCKED (external)**, %d PARTIAL, %d INCOMPLETE, %d INVALID — of %d  " % (
    cnt["pass"], cnt["blocked_external"], cnt["partial"], cnt["incomplete"], cnt["invalid"], len(games)))
lines.append("Program gate: **%s**" % ("PASS" if ok else "NOT PASSED"))
if nas_errors:
    lines.append("")
    lines.append("## NAS / inventory errors")
    for e in nas_errors[:30]:
        lines.append("- %s" % e)
lines.append("")
lines.append("| AppID | Game | Track | Install | Launch | Visible | Interactive | Save | Audio | Perf | Verdict | Evidence | Notes |")
lines.append("|---:|---|---|---|---|---|---|---|---|---|---|---|---|")
for r in rows:
    notes = r["notes"] or "; ".join(r["issues"])
    lines.append("| %d | %s | %s | %s | %s | %s | %s | %s | %s | %s | %s | `%s` | %s |" % (
        r["appid"], (r["title"] or "").replace("|", "/"), r["track"], r["install"], r["launch"],
        r["visible"], r["interactive"], r["save"], (r["audio"] or "").replace("|", "/"),
        (r["perf"] or "").replace("|", "/"), r["verdict"],
        r["evidence"] or "-", (notes or "").replace("|", "/").replace("\n", " ")))
lines.append("")
lines.append("Exact evidence paths are listed in the evidence column and in `%s`." % rel_ev(out_path))
with open(md_path, "w", encoding="utf-8") as f:
    f.write("\n".join(lines) + "\n")

print("\n".join(lines))
print("")
print("acceptance: ok=%s counts=%s -> %s, %s" % (ok, json.dumps(doc["counts"], sort_keys=True), out_path, md_path))
sys.exit(0 if ok else 1)
PYEOF
