"""Shared fixture builders for tools/games tests (no real game data)."""
import hashlib
import os
import struct
import subprocess
import sys

TESTS_DIR = os.path.dirname(os.path.abspath(__file__))
GAMES_DIR = os.path.dirname(TESTS_DIR)
REPO_ROOT = os.path.dirname(os.path.dirname(GAMES_DIR))


def fake_elf(path, bits=64, machine=0x3E):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    hdr = bytearray(64)
    hdr[0:4] = b"\x7fELF"
    hdr[4] = 2 if bits == 64 else 1
    hdr[5] = 1
    hdr[6] = 1
    struct.pack_into("<H", hdr, 16, 2)  # ET_EXEC
    struct.pack_into("<H", hdr, 18, machine)
    struct.pack_into("<I", hdr, 20, 1)
    with open(path, "wb") as f:
        f.write(bytes(hdr) + b"\x00" * 64)


def fake_pe(path, machine=0x8664):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    data = bytearray(256)
    data[0:2] = b"MZ"
    struct.pack_into("<I", data, 0x3C, 0x80)
    data[0x80:0x84] = b"PE\x00\x00"
    struct.pack_into("<H", data, 0x84, machine)
    with open(path, "wb") as f:
        f.write(bytes(data))


def write_acf(path, appid, name, installdir, size, stateflags=4, buildid="100"):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    text = (
        '"AppState"\n{\n'
        '\t"appid"\t\t"%s"\n'
        '\t"universe"\t\t"1"\n'
        '\t"name"\t\t"%s"\n'
        '\t"StateFlags"\t\t"%s"\n'
        '\t"installdir"\t\t"%s"\n'
        '\t"LastUpdated"\t\t"1790000000"\n'
        '\t"SizeOnDisk"\t\t"%s"\n'
        '\t"StagingSize"\t\t"0"\n'
        '\t"buildid"\t\t"%s"\n'
        '\t"InstalledDepots"\n\t{\n\t}\n}\n'
    ) % (appid, name, stateflags, installdir, size, buildid)
    with open(path, "w") as f:
        f.write(text)
    return path


def build_fixture_nas(root, apps=None):
    """Build a tiny fake Steam library.

    apps: list of dicts {appid,name,installdir,stateflags,buildid,files:{rel:bytes}}
    Includes default Necesse-like app 1169040 if apps is None.
    """
    if apps is None:
        apps = [{
            "appid": 1169040, "name": "Necesse", "installdir": "Necesse",
            "stateflags": 6, "buildid": "27112537",
            "files": {
                "Necesse.jar": b"jar-bytes" * 10,
                "jre/bin/java": None,  # special: fake ELF
                "config/settings.txt": b"hello\n",
            },
        }]
    sa = os.path.join(root, "steamapps")
    os.makedirs(sa, exist_ok=True)
    for a in apps:
        files = a.get("files", {})
        gdir = os.path.join(sa, "common", a["installdir"])
        os.makedirs(gdir, exist_ok=True)
        total = 0
        for rel, content in files.items():
            p = os.path.join(gdir, rel)
            os.makedirs(os.path.dirname(p), exist_ok=True)
            if content is None:
                fake_elf(p)
            else:
                with open(p, "wb") as f:
                    f.write(content)
            total += os.path.getsize(p)
        size = a.get("size", total)
        write_acf(os.path.join(sa, "appmanifest_%d.acf" % a["appid"]),
                  a["appid"], a["name"], a["installdir"], size,
                  stateflags=a.get("stateflags", 4), buildid=a.get("buildid", "100"))
    return sa


def run_inventory(nas, out_json):
    out_md = os.path.splitext(out_json)[0] + ".md"
    p = subprocess.run([sys.executable, os.path.join(GAMES_DIR, "inventory.py"),
                        "--nas", nas, "--out", out_json, "--md", out_md],
                       capture_output=True, text=True)
    if p.returncode != 0:
        raise RuntimeError("inventory.py failed: %s\n%s" % (p.stdout, p.stderr))
    return out_json, out_md


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            b = f.read(65536)
            if not b:
                break
            h.update(b)
    return h.hexdigest()
