#!/usr/bin/env python3
"""HobbyOS Steam-games HTTP staging server (T1.2, read-only).

Serves a Steam library root (normally the NAS master /mnt/fast/games) to the
HobbyOS guest over HTTP so games can be copied without NFS support in the
guest.  The server never writes to the library.

Endpoints
---------
  GET /health
      JSON {"ok": true, "root": "<root>"}
  GET /tar?rel=common/<installdir>
      Streams a PAX tar of <root>/<rel>; every tar member is prefixed with
      <rel>/ so the guest can extract with `tar -xf - -C steamapps`.
  GET /file?rel=steamapps/appmanifest_<appid>.acf
      Serves one regular file with Content-Length.
  GET /stat?rel=<path>
      JSON metadata: type, files, bytes, digest (same digest scheme as
      install_game.py, useful for preflight checks).

Usage
-----
  python3 tools/games/stage_server.py --root /mnt/fast/games --port 8770
  python3 tools/games/stage_server.py --root /mnt/fast/games --port 0
      (prints STAGE_SERVER_PORT=<port> on stdout and flushes; --port 0 lets
       install_game.py pick a free port)

Security: every `rel` is resolved under --root with realpath+commonpath;
absolute paths, `..`, and symlink escapes are rejected with 400/403.
"""
import argparse
import hashlib
import http.server
import json
import os
import posixpath
import shutil
import signal
import sys
import tarfile
import threading
import urllib.parse

DEFAULT_ROOT = "/mnt/fast/games"


def _safe_rel(rel):
    """Return a normalised relative path or None if it escapes the root."""
    if not rel or "\x00" in rel:
        return None
    rel = rel.replace("\\", "/")
    if rel.startswith("/"):
        return None
    norm = posixpath.normpath(rel)
    if norm in (".", "..") or norm.startswith("../") or "/../" in ("/" + norm + "/"):
        return None
    if norm == "":
        return None
    return norm


def tree_digest(path):
    """Deterministic digest of a directory tree (paths+sizes+link targets).

    Matches install_game.py / run_game.py digest scheme:
      F<TAB>relpath<TAB>size
      L<TAB>relpath<TAB>linktarget
    Lines are sorted and SHA-256 hashed (UTF-8).
    """
    entries = []
    files = 0
    total = 0

    def walk(d, prefix):
        nonlocal files, total
        with os.scandir(d) as it:
            for e in sorted(it, key=lambda x: x.name):
                rel = prefix + "/" + e.name if prefix else e.name
                if e.is_symlink():
                    entries.append("L\t%s\t%s" % (rel, os.readlink(e.path)))
                elif e.is_dir(follow_symlinks=False):
                    walk(e.path, rel)
                elif e.is_file(follow_symlinks=False):
                    st = e.stat(follow_symlinks=False)
                    entries.append("F\t%s\t%d" % (rel, st.st_size))
                    files += 1
                    total += st.st_size

    walk(path, "")
    entries.sort()
    h = hashlib.sha256()
    for line in entries:
        h.update((line + "\n").encode("utf-8", "surrogateescape"))
    return {"files": files, "entries": len(entries), "bytes": total, "digest": h.hexdigest()}


class StageHandler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.0"
    server_version = "HobbyOSStage/1.0"
    quiet = False

    # -- helpers -----------------------------------------------------------
    def log_message(self, format, *args):
        if not self.quiet:
            sys.stderr.write("stage_server[%s]: %s\n" % (self.address_string(), format % args))

    def _json(self, code, obj):
        data = json.dumps(obj).encode()
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        try:
            self.wfile.write(data)
        except (BrokenPipeError, ConnectionResetError):
            pass

    def _err(self, code, msg):
        self._json(code, {"ok": False, "error": msg})

    def _resolve(self, raw_rel, want):
        rel = _safe_rel(raw_rel)
        if rel is None:
            self._err(400, "invalid rel path")
            return None, None
        root = self.server.root_real
        # A NAS root (/mnt/fast/games) holds steamapps/; also accept rels
        # relative to the Steam library dir (common/<game>, appmanifest_*.acf).
        candidates = [os.path.realpath(os.path.join(root, rel))]
        sa = getattr(self.server, "steamapps_real", None)
        if sa and sa != root:
            candidates.append(os.path.realpath(os.path.join(sa, rel)))
        target = None
        for cand in candidates:
            if not (cand == root or cand.startswith(root + os.sep)):
                continue  # symlink escape
            if os.path.exists(cand):
                target = cand
                break
        if target is None:
            if any(not (c == root or c.startswith(root + os.sep)) for c in candidates):
                self._err(403, "path escapes root")
            else:
                self._err(404, "not found: %s" % rel)
            return None, None
        if want == "dir" and not os.path.isdir(target):
            self._err(400, "not a directory: %s" % rel)
            return None, None
        if want == "file" and not os.path.isfile(target):
            self._err(400, "not a regular file: %s" % rel)
            return None, None
        return rel, target

    # -- GET ---------------------------------------------------------------
    def do_GET(self):
        u = urllib.parse.urlparse(self.path)
        q = urllib.parse.parse_qs(u.query)
        path = u.path
        if path == "/health":
            self._json(200, {"ok": True, "root": self.server.root_real,
                             "schema": "hobbyos-games-stage-v1"})
            return
        if path == "/tar":
            if not q.get("rel"):
                self._err(400, "missing rel")
                return
            rel, target = self._resolve(q["rel"][0], "dir")
            if rel is None:
                return
            self._send_tar(rel, target)
            return
        if path == "/file":
            if not q.get("rel"):
                self._err(400, "missing rel")
                return
            rel, target = self._resolve(q["rel"][0], "file")
            if rel is None:
                return
            self._send_file(target)
            return
        if path == "/stat":
            if not q.get("rel"):
                self._err(400, "missing rel")
                return
            root = self.server.root_real
            rel = _safe_rel(q["rel"][0])
            if rel is None:
                self._err(400, "invalid rel path")
                return
            cands = [os.path.realpath(os.path.join(root, rel))]
            sa = getattr(self.server, "steamapps_real", None)
            if sa and sa != root:
                cands.append(os.path.realpath(os.path.join(sa, rel)))
            target = None
            escaped = False
            for cand in cands:
                if not (cand == root or cand.startswith(root + os.sep)):
                    escaped = True
                    continue
                if os.path.exists(cand):
                    target = cand
                    break
            if target is None:
                self._err(403 if escaped else 404, "path escapes root" if escaped else "not found")
                return
            if os.path.isdir(target):
                info = {"ok": True, "rel": rel, "type": "dir"}
                info.update(tree_digest(target))
            else:
                info = {"ok": True, "rel": rel, "type": "file",
                        "bytes": os.path.getsize(target)}
            self._json(200, info)
            return
        self._err(404, "unknown endpoint")

    def _send_file(self, target):
        try:
            st = os.stat(target)
            f = open(target, "rb")
        except OSError as e:
            self._err(404, "cannot open: %s" % e)
            return
        with f:
            self.send_response(200)
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Content-Length", str(st.st_size))
            self.end_headers()
            try:
                shutil.copyfileobj(f, self.wfile, 1024 * 1024)
            except (BrokenPipeError, ConnectionResetError):
                pass

    def _send_tar(self, rel, target):
        self.send_response(200)
        self.send_header("Content-Type", "application/x-tar")
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        try:
            with tarfile.open(fileobj=self.wfile, mode="w|", format=tarfile.PAX_FORMAT) as tf:
                tf.add(target, arcname=rel, recursive=True)
        except (BrokenPipeError, ConnectionResetError):
            pass
        except Exception as e:  # headers already sent; log and drop connection
            sys.stderr.write("stage_server: tar failed for %s: %s\n" % (rel, e))


class StageServer(http.server.ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True

    def __init__(self, addr, handler, root):
        self.root_real = os.path.realpath(root)
        sa = os.path.join(self.root_real, "steamapps")
        self.steamapps_real = os.path.realpath(sa) if os.path.isdir(sa) else self.root_real
        super().__init__(addr, handler)


def make_server(root, bind="127.0.0.1", port=0, quiet=False):
    if not os.path.isdir(root):
        raise SystemExit("stage_server: root is not a directory: %s" % root)
    handler = type("BoundStageHandler", (StageHandler,), {"quiet": quiet})
    srv = StageServer((bind, port), handler, root)
    return srv


def main(argv=None):
    ap = argparse.ArgumentParser(description="HobbyOS games HTTP staging server (read-only)")
    ap.add_argument("--root", default=DEFAULT_ROOT, help="Steam library root (default %(default)s)")
    ap.add_argument("--bind", default="0.0.0.0", help="listen address (default %(default)s)")
    ap.add_argument("--port", type=int, default=8770, help="0 = ephemeral (prints STAGE_SERVER_PORT=)")
    ap.add_argument("--quiet", action="store_true")
    args = ap.parse_args(argv)
    srv = make_server(args.root, args.bind, args.port, args.quiet)
    port = srv.server_address[1]
    if args.port == 0:
        print("STAGE_SERVER_PORT=%d" % port, flush=True)
    else:
        print("stage_server: http://%s:%d root=%s" % (args.bind, port, srv.root_real), flush=True)

    def _stop(signum, frame):
        threading.Thread(target=srv.shutdown, daemon=True).start()

    signal.signal(signal.SIGTERM, _stop)
    signal.signal(signal.SIGINT, _stop)
    try:
        srv.serve_forever(poll_interval=0.2)
    finally:
        srv.server_close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
