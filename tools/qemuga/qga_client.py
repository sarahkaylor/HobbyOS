#!/usr/bin/env python3
"""Minimal QEMU Guest Agent client for the HobbyOS virtio-serial agent tests.

Connects to a QGA unix socket (local QEMU `-chardev socket,path=...` or
Proxmox `/var/run/qemu-server/<vmid>.qga`) and performs the same handshake
Proxmox uses: guest-sync-delimited followed by one command, expecting the
0xFF-prefixed sync reply plus the command reply.

Usage:
  qga_client.py --socket /tmp/qga.sock ping
  qga_client.py --socket /tmp/qga.sock osinfo
  qga_client.py --socket /tmp/qga.sock exec -- /bin/sh -c 'echo hi'
Selection commands map to the guest-* protocol names; extra args become the
guest-exec argument list.
"""
import argparse
import base64
import json
import socket
import sys
import time


def recv_lines(sock, want_prefix=False, deadline=5.0):
    sock.settimeout(deadline)
    buf = b""
    out = []
    end = time.time() + deadline
    while time.time() < end:
        try:
            chunk = sock.recv(65536)
        except socket.timeout:
            break
        if not chunk:
            break
        buf += chunk
        if want_prefix:
            # Proxmox's pattern: 0xFF then two JSON lines (sync reply + reply)
            while b"\xff" in buf:
                pre, rest = buf.split(b"\xff", 1)
                if rest.count(b"\n") >= 2:
                    buf = rest
                    lines = rest.split(b"\n", 2)
                    out.extend(lines[:2])
                    buf = lines[2]
                    return [x.strip() for x in out if x.strip()]
                break
        else:
            while b"\n" in buf:
                line, buf = buf.split(b"\n", 1)
                line = line.strip()
                if line:
                    out.append(line)
            if out and not want_prefix:
                return out
    return [x.rstrip(b"\r") for x in out if x.strip()]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--socket", required=True)
    ap.add_argument("command")
    ap.add_argument("rest", nargs=argparse.REMAINDER)
    args = ap.parse_args()

    cmdmap = {
        "ping": "guest-ping",
        "info": "guest-info",
        "osinfo": "guest-get-osinfo",
        "host-name": "guest-get-host-name",
        "network-get-interfaces": "guest-network-get-interfaces",
        "get-time": "guest-get-time",
        "fsfreeze-status": "guest-fsfreeze-status",
        "fsfreeze-freeze": "guest-fsfreeze-freeze",
        "fsfreeze-thaw": "guest-fsfreeze-thaw",
        "get-qmp": "guest-get-qmp",
        "announce": None,
    }
    sync_id = 12345678
    if args.command == "exec":
        rest = args.rest
        if rest and rest[0] == "--":
            rest = rest[1:]
        if not rest:
            ap.error("exec needs a command")
        cmd = "guest-exec"
        arguments = {"path": rest[0], "arg": rest[1:], "capture-output": True}
        prefix = json.dumps({"execute": "guest-sync-delimited",
                             "arguments": {"id": sync_id}}) + "\n"
        payload = prefix + json.dumps({"execute": cmd, "arguments": arguments}) + "\n"
        s = socket.socket(socket.AF_UNIX)
        s.settimeout(5)
        s.connect(args.socket)
        s.sendall(payload.encode())
        lines = recv_lines(s, want_prefix=True, deadline=5)
        sync_obj = None
        resp = None
        for ln in lines:
            try:
                o = json.loads(ln)
            except Exception:
                continue
            if sync_obj is None and isinstance(o.get("return"), int):
                sync_obj = o
            else:
                resp = o
        if not resp or "return" not in resp:
            print("exec failed response:", lines)
            return 1
        pid = resp["return"]["pid"]
        # poll exec-status
        for _ in range(100):
            poll = json.dumps({"execute": "guest-sync-delimited",
                               "arguments": {"id": sync_id + 1}}) + "\n" + \
                   json.dumps({"execute": "guest-exec-status",
                               "arguments": {"pid": pid}}) + "\n"
            s.sendall(poll.encode())
            lns = recv_lines(s, want_prefix=True, deadline=5)
            st = None
            got_sync = False
            for ln in lns:
                try:
                    o = json.loads(ln)
                except Exception:
                    continue
                if not got_sync and isinstance(o.get("return"), int):
                    got_sync = True
                    continue
                st = o
            if st and st.get("return", {}).get("exited"):
                fake = dict(st["return"])
                fake["out-data"] = base64.b64decode(fake.pop("out-data", "")).decode("utf-8", "replace")
                fake["err-data"] = base64.b64decode(fake.pop("err-data", "")).decode("utf-8", "replace")
                print(json.dumps(fake))
                return 0 if fake.get("exitcode") == 0 else 1
            time.sleep(0.1)
        print("exec timeout")
        return 2

    cmd = cmdmap.get(args.command, args.command)
    if not cmd.startswith("guest-"):
        cmd = "guest-" + cmd
    prefix = json.dumps({"execute": "guest-sync-delimited",
                         "arguments": {"id": sync_id}}) + "\n"
    payload = prefix + json.dumps({"execute": cmd, "arguments": {}}) + "\n"
    s = socket.socket(socket.AF_UNIX)
    s.settimeout(5)
    s.connect(args.socket)
    s.sendall(payload.encode())
    lines = recv_lines(s, want_prefix=True, deadline=5)
    vals = []
    for ln in lines:
        try:
            vals.append(json.loads(ln))
        except Exception:
            pass
    if len(vals) < 2:
        print("unexpected response:", lines)
        return 1
    sync_obj, resp = vals[0], vals[1]
    if sync_obj.get("return") != sync_id:
        print("bad sync reply:", sync_obj)
        return 1
    print(json.dumps(resp, indent=2))
    return 0 if "return" in resp else 1


if __name__ == "__main__":
    sys.exit(main())
