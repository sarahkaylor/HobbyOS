#!/usr/bin/env python3
"""src/user/hbrdp/e2e_mock_test.py — Live HTTP/HTTPS/WSS integration test for hbrdpd."""
import base64
import hashlib
import http.client
import json
import os
import shutil
import socket
import ssl
import struct
import subprocess
import sys
import tempfile
import time


def http_req(port, method, path, body=None, cookie=None, use_tls=False, extra_hdrs=None):
    if use_tls:
        ctx = ssl._create_unverified_context()
        conn = http.client.HTTPSConnection("127.0.0.1", port, timeout=5, context=ctx)
    else:
        conn = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
    hdrs = {}
    if body is not None:
        hdrs["Content-Type"] = "application/json"
    if cookie:
        hdrs["Cookie"] = cookie
    if extra_hdrs:
        hdrs.update(extra_hdrs)
    conn.request(method, path, body=body, headers=hdrs)
    resp = conn.getresponse()
    data = resp.read()
    headers = dict((k.lower(), v) for k, v in resp.getheaders())
    conn.close()
    return resp.status, headers, data


def extract_cookie(headers):
    sc = headers.get("set-cookie", "")
    assert "hbrdp_sid=" in sc, f"Missing hbrdp_sid in Set-Cookie: {sc}"
    assert "httponly" in sc.lower(), f"Missing HttpOnly: {sc}"
    assert "samesite=strict" in sc.lower(), f"Missing SameSite=Strict: {sc}"
    return sc.split(";")[0].strip()


def ws_connect(port, cookie=None, use_tls=False):
    raw = socket.create_connection(("127.0.0.1", port), timeout=5)
    if use_tls:
        ctx = ssl._create_unverified_context()
        sock = ctx.wrap_socket(raw, server_hostname="localhost")
    else:
        sock = raw
    key = base64.b64encode(os.urandom(16)).decode()
    lines = [
        "GET /ws HTTP/1.1",
        f"Host: 127.0.0.1:{port}",
        "Upgrade: websocket",
        "Connection: Upgrade",
        f"Sec-WebSocket-Key: {key}",
        "Sec-WebSocket-Version: 13",
    ]
    if cookie:
        lines.append(f"Cookie: {cookie}")
    req = ("\r\n".join(lines) + "\r\n\r\n").encode()
    sock.sendall(req)

    buf = b""
    while b"\r\n\r\n" not in buf:
        chunk = sock.recv(4096)
        if not chunk:
            break
        buf += chunk
    hdr_part, rest = buf.split(b"\r\n\r\n", 1)
    status_line = hdr_part.decode().splitlines()[0]
    code = int(status_line.split()[1])
    if code != 101:
        sock.close()
        return code, None, b""
    expected_accept = base64.b64encode(
        hashlib.sha1((key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest()
    ).decode()
    assert expected_accept.encode() in hdr_part, f"Bad Sec-WebSocket-Accept: {hdr_part}"
    return 101, sock, rest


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

    def read_exact(self, n):
        while len(self.buf) < n:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise EOFError("ws eof")
            self.buf.extend(chunk)
        out = bytes(self.buf[:n])
        del self.buf[:n]
        return out

    def recv_frame(self):
        b0, b1 = self.read_exact(2)
        opcode = b0 & 0x0F
        plen = b1 & 0x7F
        if plen == 126:
            (plen,) = struct.unpack("!H", self.read_exact(2))
        elif plen == 127:
            (plen,) = struct.unpack("!Q", self.read_exact(8))
        payload = self.read_exact(plen)
        return opcode, payload


def start_daemon(bin_path, http_port, https_port, auth_db, www_dir, extra_args=None):
    cmd = [
        bin_path,
        "--mock-capture",
        "--http-port", str(http_port),
        "--https-port", str(https_port),
        "--auth-db", auth_db,
        "--www-dir", www_dir,
        "--fps", "90",
        "--bitrate", "20",
        "--log-input",
    ]
    if extra_args:
        cmd.extend(extra_args)
    proc = subprocess.Popen(
        cmd,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
    )
    deadline = time.time() + 10.0
    while time.time() < deadline:
        try:
            st, _, _ = http_req(http_port, "GET", "/api/auth/status")
            if st == 200:
                return proc
        except Exception:
            time.sleep(0.05)
    out, _ = proc.communicate(timeout=2)
    raise RuntimeError(f"Daemon failed to start:\n{out}")


def main():
    bin_path = sys.argv[1] if len(sys.argv) > 1 else "/tmp/hbrdp-src/out/hbrdpd"
    tmp = tempfile.mkdtemp(prefix="hbrdp_e2e_")
    http_port = 18080
    https_port = 18443
    auth_db = os.path.join(tmp, "sub", "auth.db")
    www_dir = os.path.join(tmp, "www")
    os.makedirs(www_dir)
    with open(os.path.join(www_dir, "index.html"), "w") as f:
        f.write("<html><body>hbrdp-test</body></html>")

    proc = None
    try:
        proc = start_daemon(bin_path, http_port, https_port, auth_db, www_dir)

        # 1. Static files & traversal check
        st, _, data = http_req(http_port, "GET", "/")
        assert st == 200 and b"hbrdp-test" in data, (st, data)
        st, _, _ = http_req(http_port, "GET", "/../etc/passwd")
        assert st == 403, f"expected 403 got {st}"

        # 2. Uninitialized status on HTTP & HTTPS
        for tls in (False, True):
            p = https_port if tls else http_port
            st, _, data = http_req(p, "GET", "/api/auth/status", use_tls=tls)
            assert st == 200
            j = json.loads(data)
            assert j == {"initialized": False, "authenticated": False, "username": ""}, j

            # Unauthenticated /api/stats -> 401
            st, _, _ = http_req(p, "GET", "/api/stats", use_tls=tls)
            assert st == 401, f"stats unauth {st}"

            # Unauthenticated /ws -> 401
            code, _, _ = ws_connect(p, cookie=None, use_tls=tls)
            assert code == 401, f"ws unauth expected 401 got {code}"

        # 3. Setup validation + first-run setup + 409 conflict
        st, _, _ = http_req(http_port, "POST", "/api/auth/setup",
                              body=json.dumps({"username": "", "password": "abc"}))
        assert st == 400

        st, hdrs, data = http_req(https_port, "POST", "/api/auth/setup",
                                  body=json.dumps({"username": "sarah", "password": "secret-pw"}),
                                  use_tls=True)
        assert st == 200, (st, data)
        cookie = extract_cookie(hdrs)

        st, _, _ = http_req(http_port, "POST", "/api/auth/setup",
                              body=json.dumps({"username": "other", "password": "pw"}))
        assert st == 409, f"expected 409 got {st}"

        # Authenticated status & stats
        st, _, data = http_req(https_port, "GET", "/api/auth/status", cookie=cookie, use_tls=True)
        assert json.loads(data) == {"initialized": True, "authenticated": True, "username": "sarah"}
        st, _, data = http_req(https_port, "GET", "/api/stats", cookie=cookie, use_tls=True)
        assert st == 200 and json.loads(data)["width"] == 1280

        # Logout revokes session
        st, _, _ = http_req(https_port, "POST", "/api/auth/logout", cookie=cookie, use_tls=True)
        assert st == 200
        st, _, _ = http_req(https_port, "GET", "/api/stats", cookie=cookie, use_tls=True)
        assert st == 401

        # 4. Restart persistence check
        proc.terminate()
        proc.wait(timeout=5)
        proc = start_daemon(bin_path, http_port, https_port, auth_db, www_dir)

        st, _, data = http_req(http_port, "GET", "/api/auth/status")
        assert json.loads(data) == {"initialized": True, "authenticated": False, "username": ""}
        st, _, _ = http_req(http_port, "POST", "/api/auth/login",
                              body=json.dumps({"username": "sarah", "password": "wrong"}))
        assert st == 401
        st, hdrs, _ = http_req(https_port, "POST", "/api/auth/login",
                               body=json.dumps({"username": "sarah", "password": "secret-pw"}),
                               use_tls=True)
        assert st == 200
        cookie = extract_cookie(hdrs)

        # 5. WSS streaming @ 90fps + PING/PONG + input injection + MJPEG fallback
        code, sock, rest = ws_connect(https_port, cookie=cookie, use_tls=True)
        assert code == 101
        reader = WsReader(sock, rest)

        # Send CLIENT_HELLO (H.264, 90fps, 20Mbps, webcodecs)
        ws_send_binary(sock, struct.pack("<BBHB B", 0x10, 1, 90, 20, 1))
        # Send PING
        ping_ts = 987654321
        ws_send_binary(sock, struct.pack("<BQ", 0x16, ping_ts))
        # Send KEY_EVENT + MOUSE_ABS + MOUSE_REL + MOUSE_BTN
        ws_send_binary(sock, struct.pack("<BHBB", 0x11, 30, 1, 0))
        ws_send_binary(sock, struct.pack("<BHHBb", 0x12, 16384, 16384, 1, 0))
        ws_send_binary(sock, struct.pack("<BhhBb", 0x13, 12, -8, 0, 1))
        ws_send_binary(sock, struct.pack("<BHBB", 0x14, 0x110, 1, 0))

        got_pong = False
        got_hello_ack = False
        h264_frames = 0
        got_keyframe = False
        legacy_audio_pkts = 0
        t_start = time.time()
        while time.time() - t_start < 1.2:
            op, payload = reader.recv_frame()
            if op != 2 or len(payload) < 24:
                continue
            ftype, codec, flags, _, seq, w, h, ts, plen = struct.unpack("<BBBB IHH Q I", payload[:24])
            body = payload[24:24 + plen]
            if ftype == 2:
                got_hello_ack = True
            elif ftype == 3:
                (echo_ts,) = struct.unpack("<Q", body[:8])
                if echo_ts == ping_ts:
                    got_pong = True
            elif ftype == 5:
                legacy_audio_pkts += 1
            elif ftype == 1 and codec == 1:
                h264_frames += 1
                assert w == 1280 and h == 720
                if flags & 1:
                    got_keyframe = True

        fps_measured = h264_frames / 1.2
        assert got_hello_ack, "missing HELLO_ACK"
        assert got_pong, "missing PONG"
        assert got_keyframe, "missing H264 keyframe"
        assert legacy_audio_pkts == 0, f"legacy client received unexpected audio: {legacy_audio_pkts}"
        assert fps_measured >= 70.0, f"WSS H264 FPS too low: {fps_measured:.1f}"

        # Switch to MJPEG_SLICES (pref_codec=2)
        ws_send_binary(sock, struct.pack("<BBHBB", 0x10, 2, 90, 20, 2))
        mjpeg_frames = 0
        t_mj = time.time()
        while time.time() - t_mj < 0.8 and mjpeg_frames < 10:
            op, payload = reader.recv_frame()
            if op != 2 or len(payload) < 24:
                continue
            ftype, codec, flags, _, seq, w, h, ts, plen = struct.unpack("<BBBB IHH Q I", payload[:24])
            if ftype == 1 and codec == 2:
                body = payload[24:24 + plen]
                nslices, slice_h = struct.unpack("<HH", body[:4])
                assert nslices == 4 and slice_h == 192
                lens = struct.unpack("<4I", body[4:20])
                off = 20
                for sl in lens:
                    jpeg_blob = body[off:off + sl]
                    assert jpeg_blob[:2] == b"\xff\xd8" and jpeg_blob[-2:] == b"\xff\xd9"
                    off += sl
                mjpeg_frames += 1
        assert mjpeg_frames >= 5, f"expected mjpeg frames, got {mjpeg_frames}"
        sock.close()

        st, _, data = http_req(https_port, "GET", "/api/stats", cookie=cookie, use_tls=True)
        stats = json.loads(data)
        assert stats["input_events"] >= 7, f"expected input_events >= 7, got {stats}"
        print(f"E2E BASE PASS: h264_fps={fps_measured:.1f}, mjpeg_frames={mjpeg_frames}, input_events={stats['input_events']}")

        # 6. Dirty-rect desktop mode (--mock-desktop): verify CAP_DIRTY_RECTS partial MJPEG + idle skip
        proc.terminate()
        proc.wait(timeout=5)
        proc = start_daemon(bin_path, http_port, https_port, auth_db, www_dir,
                            extra_args=["--mock-desktop"])
        st, hdrs, _ = http_req(https_port, "POST", "/api/auth/login",
                               body=json.dumps({"username": "sarah", "password": "secret-pw"}),
                               use_tls=True)
        assert st == 200
        cookie = extract_cookie(hdrs)
        code, sock, rest = ws_connect(https_port, cookie=cookie, use_tls=True)
        assert code == 101
        reader = WsReader(sock, rest)
        # Advertise WASM_SIMD (bit 1) | DIRTY_RECTS (bit 6 = 0x40) requesting MJPEG (codec=2)
        ws_send_binary(sock, struct.pack("<BBHBB", 0x10, 2, 60, 15, (1 << 1) | (1 << 6)))
        full_cnt = 0
        part_cnt = 0
        got_scap_dirty = False
        first_hello_codec = None
        t_d = time.time()
        while time.time() - t_d < 0.7 or part_cnt < 10:
            if time.time() - t_d >= 2.0:
                break
            op, payload = reader.recv_frame()
            if op != 2 or len(payload) < 24:
                continue
            ftype, codec, flags, _, seq, w, h, ts, plen = struct.unpack("<BBBB IHH Q I", payload[:24])
            body = payload[24:24 + plen]
            if ftype == 2 and len(body) >= 8:
                ack_codec, _, _, scaps = struct.unpack("<BBHI", body[:8])
                if first_hello_codec is None:
                    first_hello_codec = ack_codec
                if scaps & (1 << 6):
                    got_scap_dirty = True
            elif ftype == 1 and codec == 2:
                if flags & (1 << 2):  # HBRDP_FLAG_PARTIAL
                    nrects, _ = struct.unpack("<HH", body[:4])
                    assert 1 <= nrects <= 16, f"bad nrects {nrects}"
                    off = 4 + nrects * 12
                    for ri in range(nrects):
                        rx, ry, rw, rh, jlen = struct.unpack("<HHHHI", body[4 + ri * 12:16 + ri * 12])
                        assert rx + rw <= w and ry + rh <= h and jlen > 0
                        jblob = body[off:off + jlen]
                        assert jblob[:2] == b"\xff\xd8" and jblob[-2:] == b"\xff\xd9"
                        off += jlen
                    part_cnt += 1
                else:
                    full_cnt += 1
        sock.close()
        assert first_hello_codec == 2, f"expected first HELLO_ACK codec=2 (MJPEG), got {first_hello_codec}"
        assert got_scap_dirty, "HELLO_ACK missing HBRDP_SCAP_DIRTY_RECTS"
        assert full_cnt >= 1, f"expected >=1 full keyframe, got {full_cnt}"
        assert part_cnt >= 5, f"expected >=5 partial MJPEG frames, got {part_cnt}"
        st, _, data = http_req(https_port, "GET", "/api/stats", cookie=cookie, use_tls=True)
        dstats = json.loads(data)
        assert dstats.get("skipped_frames", 0) >= 1, f"expected skipped_frames >= 1, got {dstats}"
        assert dstats.get("partial_frames", 0) >= 5, f"expected partial_frames >= 5, got {dstats}"
        print(f"E2E DIRTY-RECT PASS: full={full_cnt}, partial={part_cnt}, skipped={dstats['skipped_frames']}, dirty_pct={dstats['dirty_pct']}")

        # 7. End-to-end Audio streaming (--mock-audio-hz 1000): Opus/PCM + frequency + mute
        proc.terminate()
        proc.wait(timeout=5)
        proc = start_daemon(bin_path, http_port, https_port, auth_db, www_dir,
                            extra_args=["--mock-audio-hz", "1000"])
        st, hdrs, _ = http_req(https_port, "POST", "/api/auth/login",
                               body=json.dumps({"username": "sarah", "password": "secret-pw"}),
                               use_tls=True)
        assert st == 200
        cookie = extract_cookie(hdrs)
        code, sock, rest = ws_connect(https_port, cookie=cookie, use_tls=True)
        assert code == 101
        reader = WsReader(sock, rest)

        # Advertise WebCodecs + Audio Opus (bit2) + Audio PCM (bit3) -> caps = 0x0D
        ws_send_binary(sock, struct.pack("<BBHBB", 0x10, 1, 60, 20, 0x0D))
        server_caps = 0
        audio_pkts = 0
        audio_codec_seen = 0
        t_aud = time.time()
        while time.time() - t_aud < 0.6:
            op, payload = reader.recv_frame()
            if op != 2 or len(payload) < 24:
                continue
            ftype, codec, flags, _, seq, w, h, ts, plen = struct.unpack("<BBBB IHH Q I", payload[:24])
            body = payload[24:24 + plen]
            if ftype == 2 and len(body) >= 8:
                _, _, _, server_caps = struct.unpack("<BBHI", body[:8])
            elif ftype == 5 and len(body) > 8:
                sr, fsamp, ch, bps = struct.unpack("<IHBB", body[:8])
                assert sr == 48000 and fsamp == 480 and ch == 2 and bps == 16
                audio_codec_seen = codec
                audio_pkts += 1
        assert (server_caps & (1 << 3)) != 0, f"missing SCAP_AUDIO_PCM in {server_caps:#x}"
        assert audio_pkts >= 30, f"expected >= 30 audio packets, got {audio_pkts}"

        # Switch to raw PCM via AUDIO_CTL (0x17: flags=1, pref_codec=2) and verify 1000 Hz sine
        ws_send_binary(sock, struct.pack("<BBBB", 0x17, 1, 2, 0))
        pcm_left = []
        t_pcm = time.time()
        while time.time() - t_pcm < 0.8 and len(pcm_left) < 480 * 20:
            op, payload = reader.recv_frame()
            if op != 2 or len(payload) < 24:
                continue
            ftype, codec, flags, _, seq, w, h, ts, plen = struct.unpack("<BBBB IHH Q I", payload[:24])
            if ftype == 5 and codec == 2 and plen == 8 + 1920:
                samples = struct.unpack("<960h", payload[32:32 + 1920])
                pcm_left.extend(samples[0::2])
        assert len(pcm_left) >= 480 * 15, f"expected PCM samples, got {len(pcm_left)}"
        rms = (sum(s * s for s in pcm_left) / len(pcm_left)) ** 0.5 / 32768.0
        zc = sum(1 for i in range(1, len(pcm_left)) if pcm_left[i - 1] <= 0 and pcm_left[i] > 0)
        meas_hz = zc / (len(pcm_left) / 48000.0)
        assert rms > 0.25, f"PCM RMS too low: {rms:.4f}"
        assert abs(meas_hz - 1000.0) < 25.0, f"expected ~1000 Hz, got {meas_hz:.1f} Hz"

        # Mute via AUDIO_CTL (0x17: flags=0) and verify audio stops
        ws_send_binary(sock, struct.pack("<BBBB", 0x17, 0, 0, 0))
        t_drain = time.time()
        while time.time() - t_drain < 0.2:
            reader.recv_frame()
        muted_audio = 0
        t_mute = time.time()
        while time.time() - t_mute < 0.35:
            op, payload = reader.recv_frame()
            if op == 2 and len(payload) >= 24 and payload[0] == 5:
                muted_audio += 1
        assert muted_audio == 0, f"received {muted_audio} audio packets while muted"
        sock.close()

        st, _, data = http_req(https_port, "GET", "/api/stats", cookie=cookie, use_tls=True)
        astats = json.loads(data)
        assert astats.get("audio_packets", 0) >= 30, f"missing audio_packets in /api/stats: {astats}"

        print(f"E2E MOCK PASS: h264_fps={fps_measured:.1f}, mjpeg_frames={mjpeg_frames}, "
              f"input_events={stats['input_events']}, audio_codec={audio_codec_seen}, "
              f"audio_pkts={audio_pkts}, pcm_hz={meas_hz:.1f}")
    finally:
        if proc:
            proc.terminate()
            try:
                proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                proc.kill()
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    main()
