# SPDX-FileCopyrightText: 2026 KIODrive authors
# SPDX-License-Identifier: LGPL-3.0-or-later

"""Portable oracle/fixture tests. These do not exercise or stand in for clients."""

from pathlib import Path
import sqlite3
import tempfile
import unittest
from urllib.parse import unquote, urlsplit

import oracle
from run import sandbox, seed
from scenarios import APPEND, CLIENTS, DEEP, MOUNT, OUT, Step, scenarios, validate_path


class Fixtures(unittest.TestCase):
    def test_matrix(self):
        for client in CLIENTS:
            for name, tree, steps in scenarios(client):
                with self.subTest(client=client, case=name):
                    initial = tree.copy()
                    for step in steps:
                        for source in step.sources:
                            self.assertIn(source, tree)
                        if step.action in ("move", "copy"):
                            self.assertIsNone(tree[step.destination])
                        after = step.apply(tree)
                        self.assertNotEqual(tree, after)
                        self.assertEqual(after[OUT + "/guard.dat"], initial[OUT + "/guard.dat"])
                        for key in after:
                            validate_path(key)
                            if key not in (MOUNT, OUT):
                                self.assertIsNone(after[key.rsplit("/", 1)[0]])
                        tree = after
                    if name == "files":
                        payload = b"replacement\r\n" + (b"" if client == "explorer" else APPEND * 2)
                        self.assertEqual(tree[DEEP + "/return.dat"], payload)
                        self.assertEqual(tree[OUT + "/export/new.dat"], payload)
                        self.assertNotIn(MOUNT + "/remote.dat", tree)
                    if name == "batch":
                        for i in range(12):
                            leaf = f"/part-{i:02d}.dat"
                            for target in [MOUNT + "/level", OUT + "/export", OUT]:
                                self.assertEqual(tree[target + leaf], bytes([i]) * 513)
                            self.assertNotIn(DEEP + leaf, tree)

    def test_reject_non_fixture_paths(self):
        for name in ("outside/../../other", "outside/CON.txt", "outside/nt:ads",
                     "outside/a\\b", "outside/file.", "outside/part-*.dat", "outside/%TEMP%",
                     "C:/Users", "//host/share", MOUNT + "2/foo", OUT):
            with self.subTest(path=name), self.assertRaises(ValueError):
                Step("delete", name)
        with self.assertRaises(ValueError):
            Step("rename", OUT + "/a", "b/c")
        with self.assertRaises(ValueError):
            Step("copy", OUT, MOUNT, ("../a",))

    def test_cleanup_on_exception_and_external_guard(self):
        with tempfile.TemporaryDirectory() as directory:
            parent = Path(directory)
            guard = parent / "guard.dat"
            guard.write_bytes(b"untouched")
            with self.assertRaisesRegex(ValueError, "Unsafe"):
                with sandbox(parent, None) as (root, _):
                    seed(root, {"outside/../../../guard.dat": b"bad"}, True)
            self.assertEqual(list(parent.iterdir()), [guard])
            self.assertEqual(guard.read_bytes(), b"untouched")

    def test_snapshot_detects_same_size_corruption_and_empty_directories(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "a").write_bytes(b"abc")
            (root / "empty").mkdir()
            expected = {"a": oracle.digest(b"abc"), "empty": None}
            self.assertEqual(oracle.snapshot(root), expected)
            (root / "a").write_bytes(b"cba")
            (root / "empty").rmdir()
            (root / "extra").mkdir()
            with self.assertRaisesRegex(AssertionError, "empty.*extra.*'a'"):
                oracle.compare("test", oracle.snapshot(root), expected)

    def test_hard_links_are_never_read_as_fixtures(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "a").write_bytes(b"x")
            (root / "b").hardlink_to(root / "a")
            with self.assertRaisesRegex(RuntimeError, "hard link"):
                oracle.snapshot(root)


class MetadataOracle(unittest.TestCase):
    def setUp(self):
        self.db = sqlite3.connect(":memory:")
        self.addCleanup(self.db.close)
        self.backend = Path.cwd() / "isolated backend"
        prefix = unquote(urlsplit(self.backend.as_uri()).path)
        self.db.executescript("""
            CREATE TABLE mounts(id,local_relpath,remote_url_canonical,protocol,state);
            CREATE TABLE items(mount_id,remote_path,windows_name,kind,size,sync_state);
            CREATE TABLE operations(mount_id,type,state);
            CREATE TABLE conflicts(id);
            INSERT INTO operations VALUES ('m','upload','Committed');
        """)
        self.db.execute("INSERT INTO mounts VALUES ('m','Fixture',?,'file','Online')", (self.backend.as_uri(),))
        self.db.execute("INSERT INTO items VALUES ('m',?,'a','file',3,'InSync')", (prefix + "/a",))
        self.db.execute("INSERT INTO items VALUES ('m',?,'old','file',3,'DeletedRemote')", (prefix + "/old",))

    def test_commits_and_tombstones(self):
        self.assertEqual(oracle.metadata(self.db, self.backend, {"a": oracle.digest(b"abc")}), 1)

    def test_stale_or_uncommitted_state(self):
        for sql in ("DELETE FROM mounts", "UPDATE mounts SET remote_url_canonical='file:///wrong'",
                    "UPDATE items SET sync_state='Uploading'", "UPDATE items SET size=2",
                    "UPDATE items SET sync_state='InSync'", "UPDATE operations SET state='Failed'",
                    "UPDATE operations SET state='Prepared'", "INSERT INTO conflicts VALUES (1)"):
            with self.subTest(sql=sql):
                self.db.execute("SAVEPOINT original")
                self.db.execute(sql)
                with self.assertRaises(AssertionError):
                    oracle.metadata(self.db, self.backend, {"a": oracle.digest(b"abc")})
                self.db.execute("ROLLBACK TO original")
                self.db.execute("RELEASE original")


if __name__ == "__main__":
    unittest.main()
