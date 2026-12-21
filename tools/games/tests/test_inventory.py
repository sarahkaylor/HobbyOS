#!/usr/bin/env python3
"""Fixture tests for tools/games/inventory.py (T1.1)."""
import json
import os
import shutil
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import fixtures as F  # noqa: E402


class TestInventory(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="hgos-inv-test-")
        self.nas = os.path.join(self.tmp, "nas")

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_inventory_schema_hashes_and_counts(self):
        F.build_fixture_nas(self.nas, apps=[
            {
                "appid": 1169040, "name": "Necesse", "installdir": "Necesse",
                "stateflags": 6, "buildid": "27112537",
                "files": {
                    "Necesse.jar": b"jar-bytes" * 128,
                    "jre/bin/java": None,
                    "data/big.bin": b"x" * 4096,
                },
            },
            {
                "appid": 1493710, "name": "Proton Experimental", "installdir": "Proton - Experimental",
                "stateflags": 4, "buildid": "42",
                "files": {"proton": b"#!/bin/sh\necho hi\n"},
            },
        ])
        out = os.path.join(self.tmp, "inventory.json")
        F.run_inventory(self.nas, out)
        inv = json.load(open(out))
        self.assertEqual(inv["schema"], "hobbyos-games-inventory-v1")
        self.assertEqual(inv["counts"]["total"], 2)
        self.assertEqual(inv["counts"]["games"], 1)
        self.assertEqual(inv["counts"]["tools"], 1)
        self.assertEqual(len(inv["apps"]), 2)
        by_id = {a["appid"]: a for a in inv["apps"]}
        nec = by_id[1169040]
        self.assertFalse(nec["is_tool"])
        self.assertEqual(nec["track"], "native")
        self.assertEqual(nec["installdir"], "Necesse")
        self.assertEqual(nec["buildid"], "27112537")
        self.assertEqual(nec["stateflags"], 6)
        self.assertEqual(nec["manifest_sha256"],
                         F.sha256_file(os.path.join(self.nas, "steamapps", "appmanifest_1169040.acf")))
        exes = {e["path"]: e for e in nec["exes"]}
        self.assertIn("jre/bin/java", exes)
        self.assertTrue(exes["jre/bin/java"]["exists"])
        self.assertEqual(exes["jre/bin/java"]["kind"], "ELF64-x86_64")
        self.assertEqual(exes["jre/bin/java"]["sha256"],
                         F.sha256_file(os.path.join(self.nas, "steamapps", "common",
                                                    "Necesse", "jre/bin/java")))
        self.assertIn("java-jre", nec["markers"])
        tool = by_id[1493710]
        self.assertTrue(tool["is_tool"])
        self.assertEqual(tool["track"], "tool")
        # markdown written
        md = os.path.splitext(out)[0] + ".md"
        self.assertTrue(os.path.isfile(md))
        self.assertIn("Necesse", open(md).read())

    def test_inventory_records_missing_launch_target(self):
        F.build_fixture_nas(self.nas, apps=[{
            "appid": 1169040, "name": "Necesse", "installdir": "Necesse",
            "stateflags": 6, "buildid": "27112537",
            "files": {"Necesse.jar": b"x"},
        }])
        out = os.path.join(self.tmp, "inventory.json")
        F.run_inventory(self.nas, out)
        inv = json.load(open(out))
        exes = inv["apps"][0]["exes"]
        java = [e for e in exes if e["path"] == "jre/bin/java"][0]
        self.assertFalse(java["exists"])
        self.assertEqual(inv["apps"][0]["hashes"], {})


if __name__ == "__main__":
    unittest.main()
