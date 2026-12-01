#!/usr/bin/env python3
"""src/user/hbrdp/qol_e2e_test.py — End-to-end QoL verification for hbrdpd.

Verifies:
  1. Persistent Local Root CA + dynamic SAN leaf provisioning, GET /ca.crt,
     GET /api/tls/info, strict CA-verified TLS 1.3 and TLS 1.2 handshakes,
     and CA continuity across leaf re-issuance on SAN/IP change.
  2. Dynamic resolution resize over verified WSS (H.264 IDR + MJPEG slices +
     even-dimension clamping + multi-client broadcast).
  3. Bidirectional clipboard sync over verified WSS (UTF-8, 48 KiB large
     payload, multi-client relay, echo suppression).
  4. Optional live X11/Xvfb XFIXES Clipboard + RANDR Resize integration test
     (runs automatically when Xvfb/xclip/xrandr are present on the host).
"""
import base64
import hashlib
import http.client
import json
import os
import select
import shutil
import socket
import ssl
import struct
import subprocess
import sys
import tempfile
import threading
import time


MSG_VIDEO_FRAME = 1
MSG_HELLO_ACK = 2
MSG_PONG = 3
MSG_STATS = 4
MSG_CLIPBOARD = 6
MSG_DISPLAY_RESIZE = 7

OP_CLIENT_HELLO = 0x10
OP_CLIPBOARD = 0x18
OP_CLIENT_RESIZE = 0x19

CAP_WEBCODECS = 1 << 0
CAP_WASM_SIMD = 1 << 1
CAP_CLIPBOARD = 1 << 4
CAP_RESIZE = 1 << 5

SCAP_CLIPBOARD = 1 << 4
SCAP_RESIZE = 1 << 5


def http_req(port, method, path, body=None, cookie=None, ssl_ctx=None, host="127.0.0.1"):
    if ssl_ctx is not None:
        conn = http.client.HTTPSConnection(host, port, timeout=5, context=ssl_ctx)
    else:
        conn = http.client.HTTPConnection(host, port, timeout=5)
    hdrs = {}
    if body is not None:
        hdrs["Content-Type"] = "application/json"
    if cookie:
        hdrs["Cookie"] = cookie
    conn.request(method, path, body=body, headers=hdrs)
    resp = conn.getresponse()
    data = resp.read()
    headers = dict((k.lower(), v) for k, v in resp.getheaders())
    conn.close()
    return resp.status, headers, data


def extract_cookie(headers):
    sc = headers.get("set-cookie", "")
    assert "hbrdp_sid=" in sc, f"Missing hbrdp_sid: {sc}"
    return sc.split(";")[0].strip()


def ws_connect(port, cookie, ssl_ctx=None, host="127.0.0.1", server_hostname="localhost"):
    raw = socket.create_connection((host, port), timeout=5)
    if ssl_ctx is not None:
        sock = ssl_ctx.wrap_socket(raw, server_hostname=server_hostname)
    else:
        sock = raw
    key = base64.b64encode(os.urandom(16)).decode()
    req = (
        "GET /ws HTTP/1.1\r\n"
        f"Host: {host}:{port}\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        f"Sec-WebSocket-Key: {key}\r\n"
        "Sec-WebSocket-Version: 13\r\n"
        f"Cookie: {cookie}\r\n\r\n"
    ).encode()
    sock.sendall(req)

    buf = b""
    while b"\r\n\r\n" not in buf:
        chunk = sock.recv(4096)
        if not chunk:
            break
        buf += chunk
    hdr_part, rest = buf.split(b"\r\n\r\n", 1)
    code = int(hdr_part.decode().splitlines()[0].split()[1])
    assert code == 101, f"WS upgrade failed: {hdr_part}"
    expected_accept = base64.b64encode(
        hashlib.sha1((key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest()
    ).decode()
    assert expected_accept.encode() in hdr_part
    return sock, rest


def ws_send_binary(sock, payload):
    mask = os.urandom(4)
    plen = len(payload)
    hdr = bytearray([0x82])
    if plen < 126:
        hdr.append(0x80 | plen)
    elif plen <= 65535:
        hdr.append(0x80 | 126)
        hdr.extend(struct.pack("!H", plen))
    else:
        hdr.append(0x80 | 127)
        hdr.extend(struct.pack("!Q", plen))
    hdr.extend(mask)
    masked = bytes(b ^ mask[i & 3] for i, b in enumerate(payload))
    sock.sendall(bytes(hdr) + masked)


class WsReader:
    def __init__(self, sock, initial=b""):
        self.sock = sock
        self.buf = bytearray(initial)

    def _fill_at_least(self, n, timeout=2.0):
        deadline = time.time() + timeout
        while len(self.buf) < n:
            rem = deadline - time.time()
            if rem <= 0:
                return False
            self.sock.settimeout(rem)
            try:
                chunk = self.sock.recv(65536)
            except socket.timeout:
                return False
            if not chunk:
                raise EOFError("ws eof")
            self.buf.extend(chunk)
        return True

    def recv_msg(self, timeout=2.0):
        if not self._fill_at_least(2, timeout):
            return None
        b0, b1 = self.buf[0], self.buf[1]
        off = 2
        plen = b1 & 0x7F
        if plen == 126:
            if not self._fill_at_least(4, timeout):
                return None
            (plen,) = struct.unpack("!H", self.buf[2:4])
            off = 4
        elif plen == 127:
            if not self._fill_at_least(10, timeout):
                return None
            (plen,) = struct.unpack("!Q", self.buf[2:10])
            off = 10
        if not self._fill_at_least(off + plen, timeout):
            return None
        payload = bytes(self.buf[off:off + plen])
        del self.buf[:off + plen]
        op = b0 & 0x0F
        if op != 2 or len(payload) < 24:
            return (op, None, None)
        hdr = struct.unpack("<BBBBIHHQI", payload[:24])
        body = payload[24:24 + hdr[8]]
        return (op, hdr, body)


def start_daemon(bin_path, http_port, https_port, auth_db, www_dir, tls_dir, extra_args=None):
    cmd = [
        bin_path,
        "--mock-capture",
        "--http-port", str(http_port),
        "--https-port", str(https_port),
        "--auth-db", auth_db,
        "--www-dir", www_dir,
        "--tls-dir", tls_dir,
        "--fps", "60",
        "--bitrate", "15",
    ]
    if extra_args:
        cmd.extend(extra_args)
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    deadline = time.time() + 10.0
    while time.time() < deadline:
        try:
            st, _, _ = http_req(http_port, "GET", "/api/auth/status")
            if st == 200:
                return proc
        except Exception:
            time.sleep(0.05)
    out, _ = proc.communicate(timeout=2)
    raise RuntimeError(f"hbrdpd failed to start:\n{out}")


def stop_proc(proc):
    if not proc:
        return
    proc.terminate()
    try:
        proc.wait(timeout=4)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait(timeout=2)


def make_strict_ctx(ca_path, tls_ver=None):
    ctx = ssl.create_default_context(cafile=ca_path)
    ctx.check_hostname = True
    ctx.verify_mode = ssl.CERT_REQUIRED
    if tls_ver is not None:
        ctx.minimum_version = tls_ver
        ctx.maximum_version = tls_ver
    return ctx


def test_tls_provisioning(bin_path, tmp, http_port, https_port, auth_db, www_dir, tls_dir):
    print("[qol-e2e] 1. TLS persistent Local Root CA + TLS 1.3/1.2 + SAN reissue...")
    proc = start_daemon(bin_path, http_port, https_port, auth_db, www_dir, tls_dir,
                        extra_args=["--tls-san", "hbrdp-test.local"])
    try:
        st, hdrs, ca_pem = http_req(http_port, "GET", "/ca.crt")
        assert st == 200, st
        assert "application/x-x509-ca-cert" in hdrs.get("content-type", ""), hdrs
        assert b"BEGIN CERTIFICATE" in ca_pem and b"END CERTIFICATE" in ca_pem

        ca_file = os.path.join(tmp, "fetched_ca.crt")
        with open(ca_file, "wb") as f:
            f.write(ca_pem)

        st, _, info_raw = http_req(http_port, "GET", "/api/tls/info")
        assert st == 200
        info1 = json.loads(info_raw)
        assert info1["enabled"] is True and info1["ca_available"] is True, info1
        assert info1["mode"] == "auto-ca", info1
        assert "DNS:localhost" in info1["sans"] and "IP:127.0.0.1" in info1["sans"], info1
        assert "DNS:hbrdp-test.local" in info1["sans"], info1

        # Strict CA-verified TLS 1.3 AND TLS 1.2 against both localhost and 127.0.0.1
        for ver_name, ver in [("TLS 1.3", ssl.TLSVersion.TLSv1_3), ("TLS 1.2", ssl.TLSVersion.TLSv1_2)]:
            ctx = make_strict_ctx(ca_file, ver)
            for host in ("localhost", "127.0.0.1"):
                st, _, data = http_req(https_port, "GET", "/api/tls/info", ssl_ctx=ctx, host=host)
                assert st == 200, (ver_name, host, st)
                assert json.loads(data)["ca_sha256"] == info1["ca_sha256"]
        print("  -> Strict CA-verified TLS 1.3 and TLS 1.2 passed for localhost & 127.0.0.1")
    finally:
        stop_proc(proc)

    # Restart with new SAN (simulates DHCP IP change) -> CA unchanged, leaf reissued, old ca.crt still trusts!
    proc2 = start_daemon(bin_path, http_port, https_port, auth_db, www_dir, tls_dir,
                         extra_args=["--tls-san", "hbrdp-test.local", "--tls-san", "192.0.2.99"])
    try:
        ctx = make_strict_ctx(ca_file)
        st, _, info2_raw = http_req(https_port, "GET", "/api/tls/info", ssl_ctx=ctx, host="127.0.0.1")
        assert st == 200
        info2 = json.loads(info2_raw)
        assert info2["ca_sha256"] == info1["ca_sha256"], "CA must persist across IP/SAN change"
        assert info2["leaf_sha256"] != info1["leaf_sha256"], "Leaf must reissue on SAN change"
        assert "IP:192.0.2.99" in info2["sans"], info2
        print("  -> CA persisted across restart + SAN-triggered leaf reissue verified strictly")
    except Exception:
        stop_proc(proc2)
        raise
    return proc2, ca_file


def test_resize_and_clipboard(proc, https_port, ca_file):
    print("[qol-e2e] 2. Dynamic resolution resize + bidirectional clipboard over verified WSS...")
    ctx = make_strict_ctx(ca_file)

    st, hdrs, _ = http_req(
        https_port, "POST", "/api/auth/setup",
        body=json.dumps({"username": "qoluser", "password": "qol-password"}),
        ssl_ctx=ctx, host="127.0.0.1",
    )
    assert st == 200, st
    cookie = extract_cookie(hdrs)

    s1, r1 = ws_connect(https_port, cookie, ssl_ctx=ctx, host="127.0.0.1", server_hostname="127.0.0.1")
    s2, r2 = ws_connect(https_port, cookie, ssl_ctx=ctx, host="127.0.0.1", server_hostname="127.0.0.1")
    rd1 = WsReader(s1, r1)
    rd2 = WsReader(s2, r2)

    try:
        caps = CAP_WEBCODECS | CAP_CLIPBOARD | CAP_RESIZE
        ws_send_binary(s1, struct.pack("<BBHBB", OP_CLIENT_HELLO, 1, 60, 15, caps))
        ws_send_binary(s2, struct.pack("<BBHBB", OP_CLIENT_HELLO, 1, 60, 15, caps))

        # Verify HELLO_ACK server_caps and initial DISPLAY_RESIZE
        got_hello = False
        got_init_resize = False
        deadline = time.time() + 3.0
        while time.time() < deadline and not (got_hello and got_init_resize):
            m = rd1.recv_msg(timeout=1.0)
            if not m or m[1] is None:
                continue
            _, hdr, body = m
            if hdr[0] == MSG_HELLO_ACK:
                _, _, _, scaps = struct.unpack("<BBHI", body[:8])
                assert (scaps & SCAP_CLIPBOARD) != 0 and (scaps & SCAP_RESIZE) != 0, hex(scaps)
                got_hello = True
            elif hdr[0] == MSG_DISPLAY_RESIZE:
                req_id, status, _, w, h, mw, mh = struct.unpack("<HBBHHHH", body[:12])
                assert req_id == 0 and status == 0 and w == 1280 and h == 720 and mw >= 1920 and mh >= 1080
                got_init_resize = True
        assert got_hello and got_init_resize

        # 2a. Resize to 1600x900 (H.264)
        ws_send_binary(s1, struct.pack("<BBHHH", OP_CLIENT_RESIZE, 0, 1, 1600, 900))
        got_ack1 = False
        got_video_1600 = False
        deadline = time.time() + 3.0
        while time.time() < deadline and not (got_ack1 and got_video_1600):
            m = rd1.recv_msg(timeout=1.0)
            if not m or m[1] is None:
                continue
            _, hdr, body = m
            if hdr[0] == MSG_DISPLAY_RESIZE:
                req_id, status, _, w, h, _, _ = struct.unpack("<HBBHHHH", body[:12])
                if req_id == 1:
                    assert status == 0 and w == 1600 and h == 900, (status, w, h)
                    got_ack1 = True
            elif hdr[0] == MSG_VIDEO_FRAME and hdr[1] == 1 and hdr[5] == 1600 and hdr[6] == 900:
                if hdr[2] & 1:  # IDR keyframe at new resolution
                    got_video_1600 = True
        assert got_ack1 and got_video_1600, (got_ack1, got_video_1600)

        # 2b. Odd dimensions 1025x769 -> CLAMPED to 1024x768
        ws_send_binary(s1, struct.pack("<BBHHH", OP_CLIENT_RESIZE, 0, 2, 1025, 769))
        got_ack2 = False
        got_video_1024 = False
        deadline = time.time() + 3.0
        while time.time() < deadline and not (got_ack2 and got_video_1024):
            m = rd1.recv_msg(timeout=1.0)
            if not m or m[1] is None:
                continue
            _, hdr, body = m
            if hdr[0] == MSG_DISPLAY_RESIZE:
                req_id, status, _, w, h, _, _ = struct.unpack("<HBBHHHH", body[:12])
                if req_id == 2:
                    assert status == 1 and w == 1024 and h == 768, (status, w, h)
                    got_ack2 = True
            elif hdr[0] == MSG_VIDEO_FRAME and hdr[5] == 1024 and hdr[6] == 768:
                got_video_1024 = True
        assert got_ack2 and got_video_1024, (got_ack2, got_video_1024)

        # 2c. Switch ws1 to MJPEG_SLICES and resize to 800x600
        ws_send_binary(s1, struct.pack("<BBHBB", OP_CLIENT_HELLO, 2, 60, 15, CAP_WASM_SIMD | CAP_CLIPBOARD | CAP_RESIZE))
        ws_send_binary(s1, struct.pack("<BBHHH", OP_CLIENT_RESIZE, 0, 3, 800, 600))
        got_ack3 = False
        got_mjpeg_800 = False
        deadline = time.time() + 3.0
        while time.time() < deadline and not (got_ack3 and got_mjpeg_800):
            m = rd1.recv_msg(timeout=1.0)
            if not m or m[1] is None:
                continue
            _, hdr, body = m
            if hdr[0] == MSG_DISPLAY_RESIZE:
                req_id, status, _, w, h, _, _ = struct.unpack("<HBBHHHH", body[:12])
                if req_id == 3:
                    assert status == 0 and w == 800 and h == 600, (status, w, h)
                    got_ack3 = True
            elif hdr[0] == MSG_VIDEO_FRAME and hdr[1] == 2 and hdr[5] == 800 and hdr[6] == 600:
                nslices, _ = struct.unpack("<HH", body[:4])
                lens = struct.unpack(f"<{nslices}I", body[4:4 + 4 * nslices])
                off = 4 + 4 * nslices
                assert body[off:off + 2] == b"\xff\xd8" and body[off + lens[0] - 2:off + lens[0]] == b"\xff\xd9"
                got_mjpeg_800 = True
        assert got_ack3 and got_mjpeg_800, (got_ack3, got_mjpeg_800)
        print("  -> Dynamic resize (1600x900 H.264 IDR, 1025x769->1024x768 clamp, 800x600 MJPEG) passed")

        # 3a. Clipboard UTF-8 relay ws1 -> ws2 without echoing back to ws1
        clip_utf8 = "Hello HobbyOS Clipboard! αβγ 🚀 café\nline2".encode("utf-8")
        ws_send_binary(s1, struct.pack("<BBBBII", OP_CLIPBOARD, 0, 0, 0, 1, len(clip_utf8)) + clip_utf8)

        got_clip_s2 = False
        deadline = time.time() + 2.5
        while time.time() < deadline and not got_clip_s2:
            m = rd2.recv_msg(timeout=0.5)
            if m and m[1] is not None and m[1][0] == MSG_CLIPBOARD:
                assert m[2][8:] == clip_utf8, (m[2][8:], clip_utf8)
                got_clip_s2 = True
        assert got_clip_s2, "ws2 did not receive clipboard from ws1"

        # Verify ws1 received NO echo of its own clipboard
        echo_check_end = time.time() + 0.35
        while time.time() < echo_check_end:
            m = rd1.recv_msg(timeout=0.1)
            if m and m[1] is not None and m[1][0] == MSG_CLIPBOARD:
                raise AssertionError("Sender ws1 received unexpected clipboard echo!")

        # 3b. Large 48 KiB payload ws2 -> ws1
        big_utf8 = ("HBRDP-LARGE-CLIPBOARD-BLOCK-0123456789ABCDEF\n" * 1100).encode("utf-8")
        assert 48000 <= len(big_utf8) <= 65536
        ws_send_binary(s2, struct.pack("<BBBBII", OP_CLIPBOARD, 0, 0, 0, 2, len(big_utf8)) + big_utf8)

        got_big_s1 = False
        deadline = time.time() + 3.0
        while time.time() < deadline and not got_big_s1:
            m = rd1.recv_msg(timeout=0.5)
            if m and m[1] is not None and m[1][0] == MSG_CLIPBOARD:
                assert m[2][8:] == big_utf8, f"big clip len mismatch {len(m[2][8:])} vs {len(big_utf8)}"
                got_big_s1 = True
        assert got_big_s1, "ws1 did not receive 48 KiB clipboard from ws2"
        print(f"  -> Bidirectional clipboard relay + zero echo + {len(big_utf8)} B payload passed")
    finally:
        s1.close()
        s2.close()


class _MockX11Server:
    """Minimal raw X11 TCP server implementing XFIXES + RANDR 1.5 wire protocol."""

    XFIXES_MAJOR = 138
    XFIXES_EV_BASE = 87
    RANDR_MAJOR = 140
    RANDR_EV_BASE = 89
    ROOT_WIN = 0x00000100
    CRTC_ID = 0x00000040
    OUTPUT_ID = 0x00000041
    MODE_1280 = 0x00000050
    MODE_1600 = 0x00000051

    def __init__(self, display_num=88):
        self.display_num = display_num
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind(("127.0.0.1", 6000 + display_num))
        self.sock.listen(4)
        self.atoms = {"PRIMARY": 1, "STRING": 31, "ATOM": 4, "INTEGER": 19}
        self.next_atom = 100
        self.cur_w, self.cur_h = 1280, 720
        self.cur_mode = self.MODE_1280
        self.modes = [
            (self.MODE_1280, 1280, 720, "1280x720"),
            (self.MODE_1600, 1600, 900, "1600x900"),
        ]
        self.next_mode = 0x00000060
        self.clip_win = 0
        self.sel_owner = 0
        self.guest_clip = b""
        self.props = {}
        self.events_log = []
        self.conn = None
        self.lock = threading.Lock()
        self.stop_ev = threading.Event()
        self.xfixes_ready = threading.Event()
        self.randr_ready = threading.Event()
        self.sel_notify_ev = threading.Event()
        self.sel_notify_data = None
        self.sel_targets_ok = False
        self.seq = 0
        self.thr = threading.Thread(target=self._run, daemon=True)
        self.thr.start()

    def _intern(self, name):
        if name not in self.atoms:
            self.atoms[name] = self.next_atom
            self.next_atom += 1
        return self.atoms[name]

    def _recv_exact(self, c, n):
        buf = bytearray()
        while len(buf) < n:
            chunk = c.recv(n - len(buf))
            if not chunk:
                raise EOFError()
            buf.extend(chunk)
        return bytes(buf)

    def _send(self, data):
        with self.lock:
            if self.conn:
                self.conn.sendall(data)

    def _send_reply(self, seq, extra_words, hdr24=b"\x00" * 24, body=b"", b1=0):
        pkt = struct.pack("<BBHI", 1, b1, seq & 0xFFFF, extra_words) + hdr24 + body
        self._send(pkt)

    def _run(self):
        self.sock.settimeout(0.5)
        while not self.stop_ev.is_set():
            try:
                c, _ = self.sock.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            self.conn = c
            try:
                self._serve(c)
            except Exception:
                pass
            finally:
                c.close()
                self.conn = None

    def _serve(self, c):
        hdr = self._recv_exact(c, 12)
        order, _, maj, _, an_len, ad_len, _ = struct.unpack("<BBHHHHH", hdr)
        assert order == ord("l") and maj == 11
        skip = ((an_len + 3) & ~3) + ((ad_len + 3) & ~3)
        if skip:
            self._recv_exact(c, skip)
        vendor = b"MOCK"
        pixmap_fmt = struct.pack("<BBB5x", 24, 32, 32)
        depth_hdr = struct.pack("<BBHI", 24, 0, 0, 0)
        screen = struct.pack(
            "<IIIIIHHHHHHIBBBB",
            self.ROOT_WIN, 0x20, 0xFFFFFF, 0x000000, 0,
            self.cur_w, self.cur_h, 338, 190, 1, 1, 0x21, 0, 0, 24, 1,
        )
        fixed = struct.pack(
            "<IIIIHHBBBBBBBB4x",
            1, 0x00200000, 0x001FFFFF, 256, len(vendor), 65535,
            1, 1, 0, 0, 32, 32, 8, 255,
        )
        body = fixed + vendor + pixmap_fmt + screen + depth_hdr
        c.sendall(struct.pack("<BBHHH", 1, 0, 11, 0, len(body) // 4) + body)

        self.seq = 0
        while not self.stop_ev.is_set():
            op, data1, req_words = struct.unpack("<BBH", self._recv_exact(c, 4))
            payload = self._recv_exact(c, (req_words - 1) * 4) if req_words > 1 else b""
            self.seq += 1
            seq = self.seq

            if op == 1:  # CreateWindow
                self.clip_win = struct.unpack("<I", payload[:4])[0]
            elif op == 16:  # InternAtom
                nlen = struct.unpack("<H", payload[:2])[0]
                aid = self._intern(payload[4:4 + nlen].decode("latin1"))
                self._send_reply(seq, 0, struct.pack("<I20x", aid))
            elif op == 18:  # ChangeProperty
                win, prop, typ, fmt = struct.unpack("<IIIB3x", payload[:16])
                (nitems,) = struct.unpack("<I", payload[16:20])
                val = payload[20:20 + nitems * (fmt // 8)]
                self.props[(win, prop)] = (typ, fmt, val)
            elif op == 19:  # DeleteProperty
                win, prop = struct.unpack("<II", payload[:8])
                self.props.pop((win, prop), None)
            elif op == 20:  # GetProperty
                win, prop = struct.unpack("<II", payload[:8])
                p = self.props.get((win, prop))
                if p:
                    ptyp, pfmt, pval = p
                    pad = (4 - (len(pval) % 4)) % 4
                    nitems = len(pval) // max(1, pfmt // 8)
                    self._send_reply(seq, (len(pval) + pad) // 4,
                                     struct.pack("<III12x", ptyp, 0, nitems),
                                     pval + b"\x00" * pad, b1=pfmt)
                    if data1:
                        self.props.pop((win, prop), None)
                else:
                    self._send_reply(seq, 0)
            elif op == 22:  # SetSelectionOwner
                self.sel_owner = struct.unpack("<I", payload[:4])[0]
            elif op == 24:  # ConvertSelection
                req_win, sel, target, prop, ts = struct.unpack("<IIIII", payload[:20])
                self.props[(req_win, prop)] = (target, 8, self.guest_clip)
                self._send(struct.pack("<BBHIIIII8x", 31, 0, seq & 0xFFFF,
                                       ts, req_win, sel, target, prop))
            elif op == 25:  # SendEvent
                ev = payload[8:40]
                if (ev[0] & 0x7F) == 31:
                    _, _, _, _, rwin, _, tgt, prop = struct.unpack("<BBHIIIII", ev[:24])
                    if prop != 0 and (rwin, prop) in self.props:
                        _, _, pval = self.props[(rwin, prop)]
                        if tgt == self.atoms.get("TARGETS"):
                            vals = struct.unpack(f"<{len(pval)//4}I", pval)
                            self.sel_targets_ok = self.atoms.get("UTF8_STRING") in vals
                        else:
                            self.sel_notify_data = pval
                            self.sel_notify_ev.set()
            elif op == 98:  # QueryExtension
                nlen = struct.unpack("<H", payload[:2])[0]
                name = payload[4:4 + nlen].decode("latin1")
                if name == "XFIXES":
                    self._send_reply(seq, 0, struct.pack("<BBBB20x", 1, self.XFIXES_MAJOR, self.XFIXES_EV_BASE, 140))
                elif name == "RANDR":
                    self._send_reply(seq, 0, struct.pack("<BBBB20x", 1, self.RANDR_MAJOR, self.RANDR_EV_BASE, 147))
                else:
                    self._send_reply(seq, 0, struct.pack("<BBBB20x", 0, 0, 0, 0))
            elif op == self.XFIXES_MAJOR:
                if data1 == 0:
                    self._send_reply(seq, 0, struct.pack("<II16x", 5, 0))
                elif data1 == 2:
                    self.xfixes_ready.set()
            elif op == self.RANDR_MAJOR:
                if data1 == 0:
                    self._send_reply(seq, 0, struct.pack("<II16x", 1, 5))
                elif data1 == 6:
                    self._send_reply(seq, 0, struct.pack("<HHHH16x", 320, 200, 1920, 1080))
                elif data1 == 7:
                    _, w, h = struct.unpack("<IHH", payload[:8])
                    self.cur_w, self.cur_h = w, h
                    self.events_log.append(("RRSetScreenSize", w, h))
                elif data1 == 8:
                    crtcs = struct.pack("<I", self.CRTC_ID)
                    outputs = struct.pack("<I", self.OUTPUT_ID)
                    mode_infos, names = b"", b""
                    for mid, mw, mh, mname in self.modes:
                        nb = mname.encode("latin1")
                        mode_infos += struct.pack(
                            "<IHHIHHHHHHHHI",
                            mid, mw, mh, 60000000, 0, 0, 0, 0, 0, 0, 0, len(nb), 0,
                        )
                        names += nb
                    rb = crtcs + outputs + mode_infos + names
                    rb += b"\x00" * ((4 - (len(rb) % 4)) % 4)
                    hdr24 = struct.pack("<IIHHHH8x", 100, 100, 1, 1, len(self.modes), len(names))
                    self._send_reply(seq, len(rb) // 4, hdr24, rb)
                    self.randr_ready.set()
                elif data1 == 16:  # RRCreateMode
                    mw, mh = struct.unpack("<HH", payload[8:12])
                    (nlen,) = struct.unpack("<H", payload[30:32])
                    mname = payload[36:36 + nlen].decode("latin1")
                    mid = self.next_mode
                    self.next_mode += 1
                    self.modes.append((mid, mw, mh, mname))
                    self.events_log.append(("RRCreateMode", mid, mw, mh, mname))
                    self._send_reply(seq, 0, struct.pack("<I20x", mid))
                elif data1 == 17:
                    self.events_log.append(("RRDestroyMode", struct.unpack("<I", payload[:4])[0]))
                elif data1 == 18:
                    self.events_log.append(("RRAddOutputMode",))
                elif data1 == 19:
                    self.events_log.append(("RRDeleteOutputMode",))
                elif data1 == 20:
                    rb = struct.pack("<II", self.OUTPUT_ID, self.OUTPUT_ID)
                    hdr24 = struct.pack("<IhhHHIHHHH", 100, 0, 0,
                                        self.cur_w, self.cur_h, self.cur_mode, 1, 1, 1, 1)
                    self._send_reply(seq, len(rb) // 4, hdr24, rb)
                elif data1 == 21:
                    crtc, _, _, _, _, mode, _ = struct.unpack("<IIIhhIH", payload[:22])
                    self.cur_mode = mode
                    self.events_log.append(("RRSetCrtcConfig", crtc, mode))
                    self._send_reply(seq, 0, struct.pack("<I20x", 101))

    def trigger_guest_clipboard(self, data_bytes):
        self.guest_clip = data_bytes
        self._send(struct.pack("<BBHIIIII8x", self.XFIXES_EV_BASE, 0, self.seq & 0xFFFF,
                               self.clip_win, 0x9999, self.atoms["CLIPBOARD"], 200, 200))

    def request_selection(self, target_name):
        tgt = self._intern(target_name)
        prop = self._intern("MOCK_REQ_PROP")
        self._send(struct.pack("<BBHIIIIII4x", 30, 0, self.seq & 0xFFFF,
                               300, self.clip_win, 0x8888, self.atoms["CLIPBOARD"], tgt, prop))

    def trigger_guest_resize(self, w, h, mode):
        self.cur_w, self.cur_h, self.cur_mode = w, h, mode
        # RRScreenChangeNotify (32 bytes)
        self._send(struct.pack("<BBHIIIIHHHHHH", self.RANDR_EV_BASE, 1, self.seq & 0xFFFF,
                               400, 400, self.ROOT_WIN, self.ROOT_WIN, 0, 0, w, h, 338, 190))

    def stop(self):
        self.stop_ev.set()
        self.sock.close()


def test_mock_x11_wire_protocol(bin_path, http_port, https_port, auth_db, www_dir, tls_dir, ca_file):
    print("[qol-e2e] 3. Raw X11 wire-protocol test (XFIXES Clipboard + RANDR built-in/custom/guest resize)...")
    x11 = _MockX11Server(display_num=88)
    proc = None
    sock = None
    try:
        proc = start_daemon(bin_path, http_port, https_port, auth_db, www_dir, tls_dir,
                            extra_args=["--display", "127.0.0.1:88"])
        assert x11.xfixes_ready.wait(timeout=3.0), "x11_bridge did not subscribe XFIXES"
        assert x11.randr_ready.wait(timeout=3.0), "x11_bridge did not query RANDR"

        ctx = make_strict_ctx(ca_file)
        st, hdrs, _ = http_req(
            https_port, "POST", "/api/auth/login",
            body=json.dumps({"username": "qoluser", "password": "qol-password"}),
            ssl_ctx=ctx, host="127.0.0.1",
        )
        assert st == 200
        cookie = extract_cookie(hdrs)
        sock, rest = ws_connect(https_port, cookie, ssl_ctx=ctx, host="127.0.0.1", server_hostname="127.0.0.1")
        rd = WsReader(sock, rest)
        ws_send_binary(sock, struct.pack("<BBHBB", OP_CLIENT_HELLO, 1, 60, 15,
                                         CAP_WEBCODECS | CAP_CLIPBOARD | CAP_RESIZE))

        # Guest X11 -> Browser Clipboard via XFIXES
        g2b = "Guest-X11-XFIXES-αβγ".encode("utf-8")
        x11.trigger_guest_clipboard(g2b)
        got = False
        dl = time.time() + 2.5
        while time.time() < dl and not got:
            m = rd.recv_msg(timeout=0.5)
            if m and m[1] and m[1][0] == MSG_CLIPBOARD and m[2][8:] == g2b:
                got = True
        assert got, "WSS did not receive guest X11 clipboard"

        # Browser -> Guest X11 Clipboard (SetSelectionOwner + TARGETS + UTF8_STRING)
        b2g = "Chrome-to-X11-UTF8 🚀".encode("utf-8")
        ws_send_binary(sock, struct.pack("<BBBBII", OP_CLIPBOARD, 0, 0, 0, 1, len(b2g)) + b2g)
        time.sleep(0.2)
        assert x11.sel_owner == x11.clip_win
        x11.request_selection("TARGETS")
        x11.request_selection("UTF8_STRING")
        assert x11.sel_notify_ev.wait(timeout=2.0) and x11.sel_targets_ok
        assert x11.sel_notify_data == b2g

        # Browser -> Guest RandR built-in mode (1600x900)
        ws_send_binary(sock, struct.pack("<BBHHH", OP_CLIENT_RESIZE, 0, 7, 1600, 900))
        got_rr1 = False
        dl = time.time() + 2.5
        while time.time() < dl and not got_rr1:
            m = rd.recv_msg(timeout=0.5)
            if m and m[1] and m[1][0] == MSG_DISPLAY_RESIZE:
                rid, st_c, _, w, h, _, _ = struct.unpack("<HBBHHHH", m[2][:12])
                if rid == 7:
                    assert st_c == 0 and w == 1600 and h == 900
                    got_rr1 = True
        assert got_rr1 and x11.cur_mode == x11.MODE_1600

        # Browser -> Guest RandR custom mode (1336x752 -> RRCreateMode + RRAddOutputMode)
        ws_send_binary(sock, struct.pack("<BBHHH", OP_CLIENT_RESIZE, 0, 8, 1336, 752))
        got_rr2 = False
        dl = time.time() + 2.5
        while time.time() < dl and not got_rr2:
            m = rd.recv_msg(timeout=0.5)
            if m and m[1] and m[1][0] == MSG_DISPLAY_RESIZE:
                rid, st_c, _, w, h, _, _ = struct.unpack("<HBBHHHH", m[2][:12])
                if rid == 8:
                    assert st_c == 0 and w == 1336 and h == 752
                    got_rr2 = True
        assert got_rr2 and any(e[0] == "RRCreateMode" and e[2] == 1336 and e[3] == 752 for e in x11.events_log)

        # Switch back to built-in 1280x720 -> verify old custom mode deleted & destroyed!
        ws_send_binary(sock, struct.pack("<BBHHH", OP_CLIENT_RESIZE, 0, 9, 1280, 720))
        got_rr3 = False
        dl = time.time() + 2.5
        while time.time() < dl and not got_rr3:
            m = rd.recv_msg(timeout=0.5)
            if m and m[1] and m[1][0] == MSG_DISPLAY_RESIZE:
                rid, st_c, _, w, h, _, _ = struct.unpack("<HBBHHHH", m[2][:12])
                if rid == 9:
                    assert st_c == 0 and w == 1280 and h == 720
                    got_rr3 = True
        assert got_rr3
        dl = time.time() + 1.0
        while time.time() < dl and not (
            any(e[0] == "RRDeleteOutputMode" for e in x11.events_log)
            and any(e[0] == "RRDestroyMode" for e in x11.events_log)
        ):
            time.sleep(0.02)
        assert any(e[0] == "RRDeleteOutputMode" for e in x11.events_log)
        assert any(e[0] == "RRDestroyMode" for e in x11.events_log)

        # Guest-initiated RandR ScreenChangeNotify (after suppress window expires)
        time.sleep(0.45)
        x11.trigger_guest_resize(1600, 900, x11.MODE_1600)
        got_guest_rr = False
        dl = time.time() + 2.5
        while time.time() < dl and not got_guest_rr:
            m = rd.recv_msg(timeout=0.5)
            if m and m[1] and m[1][0] == MSG_DISPLAY_RESIZE:
                rid, st_c, _, w, h, _, _ = struct.unpack("<HBBHHHH", m[2][:12])
                if rid == 0 and w == 1600 and h == 900:
                    got_guest_rr = True
        assert got_guest_rr, "Guest-initiated RRScreenChangeNotify did not reach WSS client"
        print("  -> X11 wire protocol (XFIXES clip, TARGETS/UTF8, built-in & custom RandR, cleanup, guest resize) passed")
    finally:
        if sock:
            sock.close()
        stop_proc(proc)
        x11.stop()


def test_live_xvfb_x11(bin_path, tmp, http_port, https_port, auth_db, www_dir, tls_dir, ca_file):
    if not shutil.which("Xvfb") or not shutil.which("xclip"):
        print("[qol-e2e] 4. Live Xvfb X11 test skipped (Xvfb or xclip not installed)")
        return

    print("[qol-e2e] 4. Live Xvfb XFIXES Clipboard + RANDR Resize integration test...")
    disp = ":77"
    xvfb = subprocess.Popen(
        ["Xvfb", disp, "-screen", "0", "1920x1080x24", "+extension", "RANDR", "+extension", "XFIXES"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
    )
    proc = None
    sock = None
    try:
        # Wait for Xvfb socket
        sock_path = "/tmp/.X11-unix/X77"
        deadline = time.time() + 5.0
        while time.time() < deadline and not os.path.exists(sock_path):
            time.sleep(0.05)
        assert os.path.exists(sock_path), "Xvfb failed to start"

        proc = start_daemon(bin_path, http_port, https_port, auth_db, www_dir, tls_dir,
                            extra_args=["--display", disp])
        time.sleep(0.5)  # allow x11_bridge to connect

        ctx = make_strict_ctx(ca_file)
        st, hdrs, _ = http_req(
            https_port, "POST", "/api/auth/login",
            body=json.dumps({"username": "qoluser", "password": "qol-password"}),
            ssl_ctx=ctx, host="127.0.0.1",
        )
        assert st == 200
        cookie = extract_cookie(hdrs)
        sock, rest = ws_connect(https_port, cookie, ssl_ctx=ctx, host="127.0.0.1", server_hostname="127.0.0.1")
        rd = WsReader(sock, rest)
        ws_send_binary(sock, struct.pack("<BBHBB", OP_CLIENT_HELLO, 1, 60, 15,
                                         CAP_WEBCODECS | CAP_CLIPBOARD | CAP_RESIZE))

        # Browser -> X11 CLIPBOARD
        b2g = "Browser-to-Xvfb UTF-8 ✓ 42"
        b2g_bytes = b2g.encode("utf-8")
        ws_send_binary(sock, struct.pack("<BBBBII", OP_CLIPBOARD, 0, 0, 0, 10, len(b2g_bytes)) + b2g_bytes)
        time.sleep(0.3)

        env = dict(os.environ, DISPLAY=disp)
        out = subprocess.check_output(["xclip", "-o", "-selection", "clipboard"], env=env, timeout=5)
        assert out.decode("utf-8") == b2g, f"Xvfb clipboard mismatch: {out!r} vs {b2g!r}"
        print("  -> Browser -> Xvfb X11 CLIPBOARD verified via xclip")

        # X11 CLIPBOARD -> Browser (via XFIXES SelectSelectionInput)
        g2b = "Xvfb-to-Browser XFIXES λ=90Hz"
        xclip_holder = subprocess.Popen(
            ["xclip", "-i", "-selection", "clipboard", "-loops", "2"],
            stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env,
        )
        xclip_holder.stdin.write(g2b.encode("utf-8"))
        xclip_holder.stdin.close()

        got_g2b = False
        deadline = time.time() + 3.0
        while time.time() < deadline and not got_g2b:
            m = rd.recv_msg(timeout=0.5)
            if m and m[1] is not None and m[1][0] == MSG_CLIPBOARD:
                if m[2][8:].decode("utf-8", errors="replace") == g2b:
                    got_g2b = True
        stop_proc(xclip_holder)
        assert got_g2b, "Did not receive Xvfb X11 CLIPBOARD change over WSS"
        print("  -> Xvfb X11 -> Browser CLIPBOARD verified via XFIXES")

        # Browser -> X11 RANDR Resize (if xrandr present)
        ws_send_binary(sock, struct.pack("<BBHHH", OP_CLIENT_RESIZE, 0, 42, 1024, 768))
        got_rr_ack = False
        deadline = time.time() + 3.0
        while time.time() < deadline and not got_rr_ack:
            m = rd.recv_msg(timeout=0.5)
            if m and m[1] is not None and m[1][0] == MSG_DISPLAY_RESIZE:
                req_id, status, _, w, h, _, _ = struct.unpack("<HBBHHHH", m[2][:12])
                if req_id == 42:
                    # Xvfb supports RANDR >= 1.2; verify status is OK/CLAMPED or clean UNSUPPORTED
                    print(f"  -> Xvfb RANDR resize req_id=42 status={status} dims={w}x{h}")
                    assert status in (0, 1), f"unexpected RandR resize status {status}"
                    assert w == 1024 and h == 768
                    got_rr_ack = True
        assert got_rr_ack, "Missing DISPLAY_RESIZE ack on Xvfb"
        if shutil.which("xrandr"):
            xr = subprocess.check_output(["xrandr", "--current"], env=env, timeout=5).decode()
            assert "current 1024 x 768" in xr, f"xrandr did not reflect 1024x768:\n{xr}"
            print("  -> xrandr confirmed Xvfb resized to 1024x768")
    finally:
        if sock:
            sock.close()
        stop_proc(proc)
        stop_proc(xvfb)


def main():
    bin_path = sys.argv[1] if len(sys.argv) > 1 else "/tmp/hbrdp-src/out/hbrdpd"
    tmp = tempfile.mkdtemp(prefix="hbrdp_qol_e2e_")
    http_port = 18180
    https_port = 18543
    auth_db = os.path.join(tmp, "auth.db")
    tls_dir = os.path.join(tmp, "certs")
    www_dir = os.path.join(tmp, "www")
    os.makedirs(www_dir)
    with open(os.path.join(www_dir, "index.html"), "w") as f:
        f.write("<html><body>hbrdp-qol-test</body></html>")

    proc = None
    try:
        proc, ca_file = test_tls_provisioning(
            bin_path, tmp, http_port, https_port, auth_db, www_dir, tls_dir
        )
        test_resize_and_clipboard(proc, https_port, ca_file)
        stop_proc(proc)
        proc = None

        test_mock_x11_wire_protocol(
            bin_path, http_port, https_port, auth_db, www_dir, tls_dir, ca_file
        )
        test_live_xvfb_x11(
            bin_path, tmp, http_port, https_port, auth_db, www_dir, tls_dir, ca_file
        )
        print("QOL E2E TEST: ALL PASSED")
    finally:
        stop_proc(proc)
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    main()
