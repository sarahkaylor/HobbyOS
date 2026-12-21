#!/usr/bin/env python3
"""Fixture tests for tools/games/install_game.py (dry-run path only; no VM)."""
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fixtures as F  # noqa: E402


class TestInstallDryRun(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="hgos-install-test-")
        self.nas = os.path.join(self.tmp, "nas")
        F.build_fixture_nas(self.nas)
        self.inv = os.path.join(self.tmp, "inventory.json")
        F.run_inventory(self.nas, self.inv)
        self.cli = os.path.join(F.GAMES_DIR, "install_game.py")

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def run_cli(self, *args):
        return subprocess.run([sys.executable, self.cli, "--appid", "1169040",
                               "--nas", self.nas, "--inventory", self.inv] + list(args),
                              capture_output=True, text=True)

    def test_dry_run_plans_stateflags_rewrite_and_hashes(self):
        p = self.run_cli("--dry-run")
        self.assertEqual(p.returncode, 0, p.stderr + p.stdout)
        out = json.loads(p.stdout)
        self.assertTrue(out["ok"])
        self.assertTrue(out["dry_run"])
        m = out["manifest"]
        self.assertEqual(m["schema"], "hobbyos-games-manifest-v1")
        self.assertEqual(m["stateflags"], {"source": "6", "staged": "4"})
        self.assertTrue(m["acf_stateflags_rewritten"])
        self.assertTrue(m["manifest_matches_inventory"])
        self.assertNotEqual(m["manifest_source_sha256"], m["manifest_staged_sha256"])
        self.assertTrue(m["exes"][0]["match"])
        self.assertEqual(m["exes"][0]["path"], "jre/bin/java")
        self.assertEqual(m["content"]["source_files"], 3)
        # staged manifest hash equals sha256 of transformed bytes
        src_text = open(os.path.join(self.nas, "steamapps", "appmanifest_1169040.acf")).read()
        staged_text = src_text.replace('"StateFlags"\t\t"6"', '"StateFlags"\t\t"4"')
        import hashlib
        self.assertEqual(m["manifest_staged_sha256"],
                         hashlib.sha256(staged_text.encode()).hexdigest())
        # stateflags on source unchanged
        self.assertIn('"StateFlags"\t\t"6"', src_text)

    def test_stale_inventory_rejected_without_force(self):
        # modify the NAS manifest after inventory generation
        acf = os.path.join(self.nas, "steamapps", "appmanifest_1169040.acf")
        txt = open(acf).read().replace('"LastUpdated"\t\t"1790000000"', '"LastUpdated"\t\t"1790000001"')
        open(acf, "w").write(txt)
        p = self.run_cli("--dry-run")
        self.assertNotEqual(p.returncode, 0)
        out = json.loads(p.stdout)
        self.assertFalse(out["ok"])
        self.assertTrue(any("manifest sha256" in e for e in out["errors"]))
        p = self.run_cli("--dry-run", "--force")
        self.assertEqual(p.returncode, 0, p.stderr + p.stdout)
        self.assertFalse(json.loads(p.stdout)["manifest"]["manifest_matches_inventory"])

    def test_unknown_appid_fails(self):
        p = subprocess.run([sys.executable, self.cli, "--appid", "999999", "--nas", self.nas,
                            "--inventory", self.inv, "--dry-run"], capture_output=True, text=True)
        self.assertNotEqual(p.returncode, 0)


if __name__ == "__main__":
    unittest.main()
