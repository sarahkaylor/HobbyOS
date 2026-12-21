#!/usr/bin/env python3
"""Fixture tests for tools/games/stage_server.py."""
import io
import os
import shutil
import sys
import tarfile
import tempfile
import threading
import unittest
import urllib.error
import urllib.parse
import urllib.request

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fixtures as F  # noqa: E402
sys.path.insert(0, F.GAMES_DIR)
import stage_server  # noqa: E402


class TestStageServer(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="hgos-stage-test-")
        self.root = os.path.join(self.tmp, "nas")
        sa = os.path.join(self.root, "steamapps")
        gdir = os.path.join(sa, "common", "Test Game")
        os.makedirs(os.path.join(gdir, "sub dir"), exist_ok=True)
        open(os.path.join(gdir, "file one.txt"), "wb").write(b"hello world\n")
        open(os.path.join(gdir, "sub dir", "bin.dat"), "wb").write(bytes(range(256)) * 8)
        os.symlink("file one.txt", os.path.join(gdir, "link.txt"))
        open(os.path.join(sa, "appmanifest_1234.acf"), "w").write('"AppState" { "appid" "1234" }\n')
        self.srv = stage_server.make_server(self.root, "127.0.0.1", 0, quiet=True)
        self.port = self.srv.server_address[1]
        self.thread = threading.Thread(target=self.srv.serve_forever, kwargs={"poll_interval": 0.05})
        self.thread.daemon = True
        self.thread.start()
        self.base = "http://127.0.0.1:%d" % self.port

    def tearDown(self):
        self.srv.shutdown()
        self.srv.server_close()
        self.thread.join(timeout=3)
        shutil.rmtree(self.tmp, ignore_errors=True)

    def get(self, path, **params):
        url = self.base + path
        if params:
            url += "?" + urllib.parse.urlencode(params)
        with urllib.request.urlopen(url, timeout=10) as r:
            return r.status, r.read()

    def test_health(self):
        st, body = self.get("/health")
        self.assertEqual(st, 200)
        import json
        d = json.loads(body)
        self.assertTrue(d["ok"])
        self.assertEqual(d["root"], os.path.realpath(self.root))

    def test_file_manifest(self):
        st, body = self.get("/file", rel="steamapps/appmanifest_1234.acf")
        self.assertEqual(st, 200)
        self.assertIn(b"1234", body)

    def test_tar_stream_members_and_contents(self):
        st, body = self.get("/tar", rel="common/Test Game")
        self.assertEqual(st, 200)
        tf = tarfile.open(fileobj=io.BytesIO(body), mode="r:")
        names = tf.getnames()
        self.assertIn("common/Test Game/file one.txt", names)
        self.assertIn("common/Test Game/sub dir/bin.dat", names)
        self.assertIn("common/Test Game/link.txt", names)
        f = tf.extractfile("common/Test Game/file one.txt")
        self.assertEqual(f.read(), b"hello world\n")
        link = tf.getmember("common/Test Game/link.txt")
        self.assertTrue(link.issym())
        self.assertEqual(link.linkname, "file one.txt")

    def test_stat_endpoint(self):
        import json
        st, body = self.get("/stat", rel="common/Test Game")
        d = json.loads(body)
        self.assertTrue(d["ok"])
        self.assertEqual(d["files"], 2)
        self.assertEqual(d["bytes"], 12 + 2048)
        self.assertEqual(len(d["digest"]), 64)

    def test_path_traversal_rejected(self):
        for rel in ("../../etc/passwd", "/etc/passwd", "common/../../steamapps/appmanifest_1234.acf"):
            url = self.base + "/file?" + urllib.parse.urlencode({"rel": rel})
            with self.assertRaises(urllib.error.HTTPError) as cm:
                urllib.request.urlopen(url, timeout=5)
            self.assertIn(cm.exception.code, (400, 403, 404))

    def test_symlink_escape_rejected(self):
        outside = os.path.join(self.tmp, "outside.txt")
        open(outside, "w").write("secret")
        os.symlink(outside, os.path.join(self.root, "steamapps", "escape.acf"))
        with self.assertRaises(urllib.error.HTTPError) as cm:
            urllib.request.urlopen(self.base + "/file?rel=steamapps/escape.acf", timeout=5)
        self.assertEqual(cm.exception.code, 403)

    def test_missing_dir_404(self):
        with self.assertRaises(urllib.error.HTTPError) as cm:
            urllib.request.urlopen(self.base + "/tar?rel=common/Nope", timeout=5)
        self.assertEqual(cm.exception.code, 404)


if __name__ == "__main__":
    unittest.main()
