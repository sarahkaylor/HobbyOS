#!/usr/bin/env python3
"""HobbyOS Steam Games inventory generator (F1).

Reads a Steam library root (e.g. /mnt/fast/games), parses every
steamapps/appmanifest_<appid>.acf, inspects the installed tree (<= 2 levels)
for engine/runtime markers and launch binaries, hashes each manifest and the
launch binaries, and writes the F1 inventory JSON plus a markdown table.

Usage:
  python3 tools/games/inventory.py --nas /mnt/fast/games \
      --out evidence/games/inventory.json --md evidence/games/inventory.md

Schema (F1):
  {generated_at, nas_root, apps:[{appid,name,installdir,size_bytes,buildid,
    stateflags,track,engine,api,exes[],hashes{...},is_tool}]}
Counts must total 30 (24 games + 6 tools).
"""
import argparse
import datetime
import glob
import hashlib
import json
import os
import re
import shutil
import struct
import subprocess
import sys

TOOL_APPIDS = {1493710, 1070560, 1391110, 1628350, 4183110, 228980}

# Measured launch targets (resolved in T0.4).  Relative to common/<installdir>.
LAUNCH_TARGETS = {
    1169040: ["jre/bin/java"],  # args: -jar Necesse.jar
    246620: ["PlagueIncEvolved.x86_64"],
    386070: ["PA"],
    294100: ["RimWorld"],
    203160: ["TombRaider.sh", "bin/TombRaider"],
    945360: ["Among Us.exe"],
    2457220: ["Avowed.exe"],
    1689620: ["start_protected_game.exe", "BLEACH_Rebirth_of_Souls.exe"],
    1903340: ["Expedition33_Steam.exe"],
    1091500: ["bin/x64/Cyberpunk2077.exe", "REDprelauncher.exe"],
    1983260: ["Dungeons of Hinterberg.exe"],
    1366540: ["DSPGAME.exe"],
    382900: ["FF6.exe", "FF6_Launcher.exe"],
    1151640: ["HorizonZeroDawn.exe"],
    275850: ["Binaries/NMS.exe"],
    403190: ["Planetbase.exe"],
    526870: ["FactoryGameSteam.exe"],
    1244090: ["SeaOfStars.exe"],
    1716740: ["Starfield.exe"],
    9350: ["bin/SupremeCommander.exe"],
    9420: ["bin/SupremeCommander.exe"],
    2623190: ["OblivionRemastered.exe"],
    1062090: ["Timberborn.exe"],
    1767750: ["WildLifeC.exe"],
}

# Engine/API knowledge measured in T0.4 (kept as overrides; detection fills gaps).
ENGINE_OVERRIDES = {
    1169040: ("Java/LWJGL 3.4.1", "OpenGL/OpenAL/GLFW"),
    246620: ("Unity Linux", "OpenGL/X11"),
    386070: ("Custom + Coherent UI/CEF", "OpenGL/OpenAL/FMOD/SDL2"),
    294100: ("WaylithCLR/.NET 10 (CoreCLR)", "Vulkan (libVulkanEx/libslang)"),
    203160: ("Feral wrapper (32-bit)", "OpenGL/SDL2/CEF/FMOD"),
    945360: ("Unity IL2CPP", "D3D11"),
    2457220: ("Unreal Engine 5", "DX12"),
    1689620: ("Unreal Engine 5", "DX12/EasyAntiCheat"),
    1903340: ("Unreal Engine 5", "DX12"),
    1091500: ("REDengine 4", "DX12"),
    1983260: ("Unity IL2CPP", "D3D11"),
    1366540: ("Unity", "D3D11"),
    382900: ("SDL2/Qt5", "D3D9/D3D11"),
    1151640: ("Decima", "DX12"),
    275850: ("Custom engine", "Vulkan"),
    403190: ("Unity", "D3D11"),
    526870: ("Unreal Engine 5", "DX12"),
    1244090: ("Unity IL2CPP", "D3D11"),
    1716740: ("Creation Engine 2", "DX12"),
    9350: ("MohoEngine", "DirectX 9"),
    9420: ("MohoEngine", "DirectX 9"),
    2623190: ("Unreal Engine 5", "DX12"),
    1062090: ("Unity", "D3D11/D3D12"),
    1767750: ("Unreal Engine", "DX12"),
}

TRACK_OVERRIDES = {
    1169040: "native", 246620: "native",
    386070: "native", 294100: "native", 203160: "native",
}


def parse_acf(path):
    text = open(path, errors="replace").read()

    def g(key):
        m = re.search(r'"%s"\s+"([^"]*)"' % re.escape(key), text, re.I)
        return m.group(1) if m else ""

    size = g("SizeOnDisk")
    state = g("StateFlags")
    return {
        "appid": int(g("appid") or re.search(r"appmanifest_(\d+)", path).group(1)),
        "name": g("name"),
        "installdir": g("installdir"),
        "size_bytes": int(size) if size.isdigit() else 0,
        "buildid": g("buildid"),
        "stateflags": int(state) if state.isdigit() else 0,
        "last_updated": g("LastUpdated"),
    }


def sha256_file(path, chunk=1024 * 1024):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            b = f.read(chunk)
            if not b:
                break
            h.update(b)
    return h.hexdigest()


def file_kind(path):
    """Classify a launch binary without external deps; use `file` when present."""
    try:
        with open(path, "rb") as f:
            head = f.read(64)
    except OSError:
        return "missing"
    if head[:4] == b"\x7fELF":
        cls = head[4]
        machine = struct.unpack_from("<H", head, 18)[0]
        bits = 64 if cls == 2 else 32 if cls == 1 else 0
        arch = {0x3E: "x86_64", 3: "i386"}.get(machine, hex(machine))
        return f"ELF{bits}-{arch}"
    if head[:2] == b"MZ":
        try:
            with open(path, "rb") as f:
                f.seek(0x3C)
                pe = struct.unpack("<I", f.read(4))[0]
                f.seek(pe + 4)
                machine = struct.unpack("<H", f.read(2))[0]
            return "PE32+-x86_64" if machine == 0x8664 else "PE32-i386" if machine == 0x14C else f"PE-{hex(machine)}"
        except OSError:
            return "PE-unknown"
    if head[:2] == b"#!":
        return "shell-script"
    return "other"


def glibc_max(path):
    """Highest GLIBC_x.y symbol version needed by an ELF, if readelf exists."""
    if not shutil.which("readelf"):
        return ""
    try:
        out = subprocess.run(["readelf", "-V", path], capture_output=True, text=True, timeout=20).stdout
    except Exception:
        return ""
    vers = re.findall(r"GLIBC_(\d+\.\d+)", out)
    if not vers:
        return ""
    return max(vers, key=lambda v: tuple(int(x) for x in v.split(".")))


def detect_markers(root):
    """Walk <= 2 levels under root; collect engine/runtime markers."""
    markers = set()
    top = set()
    try:
        for name in os.listdir(root):
            top.add(name)
    except OSError:
        return markers
    checks = [
        ("UnityPlayer.dll", "unity-mono"),
        ("GameAssembly.dll", "unity-il2cpp"),
        ("UnityPlayer.so", "unity-linux"),
        ("Engine", "unreal"),
        ("jre", "java-jre"),
        ("renpy", "renpy"),
        ("EasyAntiCheat", "easyanticheat"),
        ("D3D12", "d3d12"),
        ("MonoBleedingEdge", "mono"),
        ("libcoreclr.so", "coreclr"),
        ("libVulkanEx.so", "libvulkanex"),
        ("steam_api.dll", "steamworks"),
        ("steam_api64.dll", "steamworks"),
        ("GameAssembly.dll", "il2cpp"),
    ]
    for fname, tag in checks:
        if fname in top:
            markers.add(tag)
    # one level down
    for d in list(top)[:80]:
        p = os.path.join(root, d)
        if not os.path.isdir(p) or os.path.islink(p):
            continue
        try:
            sub = set(os.listdir(p))
        except OSError:
            continue
        for fname, tag in checks:
            if fname in sub:
                markers.add(tag)
    return markers


def inspect_app(app, common_root, do_hash=True):
    d = os.path.join(common_root, app["installdir"])
    markers = detect_markers(d) if os.path.isdir(d) else set()
    engine, api = ENGINE_OVERRIDES.get(app["appid"], ("", ""))
    if not engine:
        if "unreal" in markers:
            engine = "Unreal Engine"
        elif "unity-il2cpp" in markers:
            engine = "Unity IL2CPP"
        elif "unity-mono" in markers or "unity-linux" in markers:
            engine = "Unity"
        elif "java-jre" in markers:
            engine = "Java"
        elif "renpy" in markers:
            engine = "Ren'Py"
    if not api:
        if "d3d12" in markers:
            api = "DX12"
        elif "unity-il2cpp" in markers or "unity-mono" in markers:
            api = "D3D11"
    track = TRACK_OVERRIDES.get(app["appid"])
    if track is None:
        if app["appid"] in TOOL_APPIDS:
            track = "tool"
        else:
            track = "windows"
    exes = []
    hashes = {}
    candidates = LAUNCH_TARGETS.get(app["appid"], [])
    if not candidates and os.path.isdir(d):
        # generic: top-level executables/scripts
        for name in sorted(os.listdir(d)):
            if name.lower().endswith((".exe", ".sh", ".x86_64")):
                candidates.append(name)
    for rel in candidates:
        p = os.path.join(d, rel)
        entry = {"path": rel, "exists": os.path.isfile(p)}
        if os.path.isfile(p):
            entry["size"] = os.path.getsize(p)
            entry["kind"] = file_kind(p)
            if entry["kind"].startswith("ELF"):
                g = glibc_max(p)
                if g:
                    entry["glibc_max"] = g
            if do_hash:
                h = sha256_file(p)
                entry["sha256"] = h
                hashes[rel] = h
        exes.append(entry)
    app.update({
        "track": track,
        "engine": engine,
        "api": api,
        "exes": exes,
        "markers": sorted(markers),
        "is_tool": app["appid"] in TOOL_APPIDS,
        "hashes": hashes,
    })
    return app


def write_md(inv, path):
    lines = [
        "# Steam library inventory",
        "",
        "Generated: %s  " % inv["generated_at"],
        "Source: `%s`  " % inv["nas_root"],
        "Counts: **%d games** + **%d tools** = %d manifests  " % (
            inv["counts"]["games"], inv["counts"]["tools"], inv["counts"]["total"]),
        "Game bytes: **%d** (%.2f GB)  " % (inv["counts"]["game_bytes"], inv["counts"]["game_bytes"] / 1e9),
        "",
        "| AppID | Name | Track | Size GB | BuildID | StateFlags | Engine / API | Launch targets (kind, sha256[:12]) |",
        "|---:|---|---|---:|---|---:|---|---|",
    ]
    for a in sorted(inv["apps"], key=lambda x: (x["is_tool"], x["name"].lower())):
        ex = "; ".join(
            "%s (%s, %s)" % (e["path"], e.get("kind", "missing"), (e.get("sha256", "")[:12] or "-"))
            for e in a["exes"]) or "-"
        lines.append("| %d | %s | %s | %.2f | %s | %d | %s / %s | %s |" % (
            a["appid"], a["name"], a["track"], a["size_bytes"] / 1e9,
            a["buildid"], a["stateflags"], a["engine"] or "?", a["api"] or "?", ex))
    open(path, "w").write("\n".join(lines) + "\n")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--nas", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--md", default="")
    ap.add_argument("--no-hash", action="store_true")
    args = ap.parse_args()
    nas = os.path.abspath(args.nas)
    sa = os.path.join(nas, "steamapps")
    common = os.path.join(sa, "common")
    apps = []
    manifest_hashes = {}
    for f in sorted(glob.glob(os.path.join(sa, "appmanifest_*.acf")),
                    key=lambda p: int(re.search(r"(\d+)", os.path.basename(p)).group(1))):
        a = parse_acf(f)
        manifest_hashes[str(a["appid"])] = sha256_file(f)
        a["manifest_sha256"] = manifest_hashes[str(a["appid"])]
        apps.append(inspect_app(a, common, do_hash=not args.no_hash))
    games = [a for a in apps if not a["is_tool"]]
    tools = [a for a in apps if a["is_tool"]]
    inv = {
        "schema": "hobbyos-games-inventory-v1",
        "generated_at": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "nas_root": nas,
        "counts": {
            "total": len(apps),
            "games": len(games),
            "tools": len(tools),
            "game_bytes": sum(a["size_bytes"] for a in games),
            "tool_bytes": sum(a["size_bytes"] for a in tools),
        },
        "apps": apps,
    }
    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    with open(args.out, "w") as f:
        json.dump(inv, f, indent=2)
        f.write("\n")
    md = args.md or os.path.splitext(args.out)[0] + ".md"
    write_md(inv, md)
    print("inventory: %d apps = %d games + %d tools; game_bytes=%d (%.2f GB); -> %s, %s" % (
        len(apps), len(games), len(tools), inv["counts"]["game_bytes"],
        inv["counts"]["game_bytes"] / 1e9, args.out, md))
    return 0


if __name__ == "__main__":
    sys.exit(main())
