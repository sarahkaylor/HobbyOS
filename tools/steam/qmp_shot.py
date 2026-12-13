#!/usr/bin/env python3
"""tools/steam/qmp_shot.py — take one screendump from a running QEMU.

    qmp_shot.py <qmp-socket> <out.ppm> [--wait SECONDS]

Used by tools/steam/steam_boot.sh --desktop: the guest runs with
`-display none` (a headless builder has no GTK), so the only way to SEE the
IceWM desktop and Steam's window is QEMU's own screendump over QMP.

Exit status: 0 wrote the file, 1 no file (QEMU never answered), 2 usage/socket.
"""
import json
import os
import socket
import sys
import time


def main() -> int:
    if len(sys.argv) < 3:
        print(__doc__.strip(), file=sys.stderr)
        return 2
    sock_path, out = sys.argv[1], sys.argv[2]
    wait = 0.0
    if "--wait" in sys.argv:
        wait = float(sys.argv[sys.argv.index("--wait") + 1])
    if not os.path.exists(sock_path):
        print(f"qmp_shot: no socket at {sock_path}", file=sys.stderr)
        return 2
    if wait:
        time.sleep(wait)
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(15)
    try:
        s.connect(sock_path)
    except OSError as e:
        print(f"qmp_shot: connect failed: {e}", file=sys.stderr)
        return 2
    f = s.makefile("rwb")

    def read_obj():
        line = f.readline()
        if not line:
            raise EOFError("qmp closed")
        return json.loads(line)

    try:
        read_obj()  # greeting
        f.write(b'{"execute":"qmp_capabilities"}\n')
        f.flush()
        read_obj()
        if os.path.exists(out):
            os.unlink(out)
        f.write(
            json.dumps(
                {"execute": "screendump", "arguments": {"filename": out}}
            ).encode()
            + b"\n"
        )
        f.flush()
        reply = read_obj()
        if "error" in reply:
            print(f"qmp_shot: screendump error: {reply['error']}", file=sys.stderr)
            return 1
    except (EOFError, OSError) as e:
        print(f"qmp_shot: {e}", file=sys.stderr)
        return 1
    finally:
        s.close()
    if not os.path.exists(out):
        print("qmp_shot: QEMU said ok but no file appeared", file=sys.stderr)
        return 1
    print(f"qmp_shot: {out} ({os.path.getsize(out)} bytes)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
