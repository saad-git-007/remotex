#!/usr/bin/env python3
"""RemoteX: the folder ZIP writer, checked with Python's zipfile and, if installed, unzip.

  test_zip.py --bin PATH_TO_test_zip [--big]

--big also checks files and offsets past 4 GiB (needs about 13 GB in the temp folder).
"""
import argparse
import errno
import os
import random
import shutil
import stat
import subprocess
import sys
import tempfile
import threading
import time
import unittest
import zipfile
from pathlib import Path

BIN = ""
BIG = False
OK, ERR_OPEN, ERR_TOO_MANY, ERR_READ, ERR_SINK = 0, 1, 2, 3, 4


class ZipTest(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="remotex-zip-")).resolve()
        self.home = self.tmp / "home"
        self.top = self.home / "Project"
        self.top.mkdir(parents=True)
        self.out = self.tmp / "out.zip"

    def tearDown(self):
        for d, subdirs, _ in os.walk(self.tmp):
            for name in subdirs:
                if not os.path.islink(os.path.join(d, name)):
                    os.chmod(os.path.join(d, name), 0o700)
        shutil.rmtree(self.tmp)

    def run_bin(self, *args, env=None):
        r = subprocess.run([BIN, *map(str, args)], capture_output=True, text=True, timeout=300, env=env)
        self.assertEqual(r.returncode, 0, r.stderr)
        return {k: int(v) for k, v in (f.split("=") for f in r.stdout.split())}

    def scan(self, folder=None, max_items=1000):
        return self.run_bin("scan", self.home, folder or self.top, max_items)

    def write(self, folder=None, max_items=1000, name="Project", stop=None):
        return self.run_bin("write", self.home, folder or self.top, max_items, name, self.out,
                            *([stop] if stop else []))

    def check_tools(self):
        with zipfile.ZipFile(self.out) as z:
            self.assertIsNone(z.testzip())
        if shutil.which("unzip"):
            r = subprocess.run(["unzip", "-tqq", str(self.out)], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)

    def test_contents_names_times_and_modes(self):
        rnd = random.Random(7)
        files = {
            "readme.txt": b"hello\n" * 5000,
            "empty.txt": b"",
            "photo.jpg": rnd.randbytes(200_000),
            "exact-block.bin": rnd.randbytes(65536 * 2),
            "one-over.bin": rnd.randbytes(65536 + 1),
            "sub/deeper/data.csv": b"1,2,3\n" * 40_000,
            ".hidden/.env": b"KEY=1\n",
            "سلام/résumé 日本.txt": "متن".encode(),
            "back\\slash.txt": b"windows would split this",
        }
        for name, data in files.items():
            p = self.top / name
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_bytes(data)
        (self.top / "empty folder").mkdir()
        (self.top / "run.sh").write_bytes(b"#!/bin/sh\n")
        os.chmod(self.top / "run.sh", 0o755)
        os.utime(self.top / "readme.txt", (1_700_000_000, 1_700_000_000))
        os.utime(self.top / "empty.txt", (0, 0))  # before 1980, the first year ZIP can store

        want = {("Project/" + n).replace("\\", "_"): d for n, d in files.items()}
        want["Project/run.sh"] = b"#!/bin/sh\n"
        st = self.write()
        self.assertEqual(st["read"], st["bytes"])
        self.assertEqual({**st, "read": 0}, self.scan())
        self.assertEqual((st["files"], st["folders"], st["skipped"]), (len(want), 5, 0))
        self.assertEqual(st["bytes"], sum(map(len, want.values())))
        self.check_tools()
        with zipfile.ZipFile(self.out) as z:
            names = z.namelist()
            self.assertEqual(len(names), len(set(names)))
            self.assertEqual(names[0], "Project/")
            self.assertEqual({n: z.read(n) for n in names if not n.endswith("/")}, want)
            self.assertIn("Project/empty folder/", names)
            self.assertTrue(all(n.startswith("Project/") for n in names))
            self.assertEqual(z.getinfo("Project/run.sh").external_attr >> 16, stat.S_IFREG | 0o755)
            self.assertEqual(z.getinfo("Project/readme.txt").date_time[:5],
                             time.localtime(1_700_000_000)[:5])
            self.assertLess(z.getinfo("Project/readme.txt").compress_size, 2000)
            self.assertLess(z.getinfo("Project/photo.jpg").compress_size, 200_200)

    def test_links_and_special_files(self):
        outside = self.tmp / "outside"
        outside.mkdir()
        (outside / "secret.txt").write_text("secret")
        (self.home / "elsewhere.txt").write_text("in home")
        (self.top / "real.txt").write_text("real")
        (self.top / "inside-link").symlink_to("real.txt")
        (self.top / "home-link").symlink_to(self.home / "elsewhere.txt")
        for name, target in (("out-file", outside / "secret.txt"), ("out-dir", outside),
                             ("out-relative", "../../outside/secret.txt"), ("loop", "."),
                             ("broken", "nowhere"), ("self", "self"), ("null", "/dev/null")):
            (self.top / name).symlink_to(target)
        os.mkfifo(self.top / "fifo")
        st = self.write()
        self.assertEqual(st["result"], OK)
        self.assertEqual((st["files"], st["folders"], st["skipped"]), (3, 0, 8))
        self.assertEqual({**st, "read": 0}, self.scan())
        self.check_tools()
        with zipfile.ZipFile(self.out) as z:
            self.assertEqual({n: z.read(n) for n in z.namelist()}, {
                "Project/": b"", "Project/real.txt": b"real",
                "Project/inside-link": b"real", "Project/home-link": b"in home"})
        self.assertNotIn(b"secret", self.out.read_bytes())

    def test_top_folder_must_be_a_real_folder_in_the_root(self):
        outside = self.tmp / "outside"
        outside.mkdir()
        (self.home / "link").symlink_to(self.top)
        (self.home / "f").write_text("x")
        for p in (outside, self.home / "link", self.home / "f", self.home / "missing",
                  self.tmp / "home-other"):
            self.assertEqual(self.scan(p)["result"], ERR_OPEN, p)
            self.assertEqual(self.write(p)["result"], ERR_OPEN, p)

    @unittest.skipIf(os.geteuid() == 0, "root can read everything")
    def test_unreadable_items_are_counted(self):
        (self.top / "ok.txt").write_text("ok")
        (self.top / "locked.txt").write_text("no")
        os.chmod(self.top / "locked.txt", 0)
        (self.top / "locked").mkdir()
        (self.top / "locked" / "x").write_text("no")
        os.chmod(self.top / "locked", 0)
        with open(os.fsencode(self.top) + b"/bad-\xff-name", "wb"):
            pass
        st = self.write()
        self.assertEqual((st["result"], st["files"], st["folders"], st["skipped"]), (OK, 1, 0, 3))
        self.check_tools()
        with zipfile.ZipFile(self.out) as z:
            self.assertEqual(z.namelist(), ["Project/", "Project/ok.txt"])

    def test_read_only_folder_can_be_extracted(self):
        (self.top / "ro").mkdir()
        (self.top / "ro" / "a").write_text("a")
        os.chmod(self.top / "ro", 0o555)
        self.assertEqual(self.write()["result"], OK)
        with zipfile.ZipFile(self.out) as z:
            self.assertEqual(z.getinfo("Project/ro/").external_attr >> 16, stat.S_IFDIR | 0o755)

    def test_item_limit(self):
        for i in range(10):
            (self.top / f"{i}").write_text("x")
        self.assertEqual(self.scan(max_items=10)["result"], OK)
        self.assertEqual(self.scan(max_items=9)["result"], ERR_TOO_MANY)
        self.assertEqual(self.write(max_items=9)["result"], ERR_TOO_MANY)

    def test_deep_nesting_stops_at_the_limit(self):
        d = self.top
        for _ in range(140):
            d = d / "d"
            d.mkdir()
        (d / "lost.txt").write_text("x")
        st = self.write()
        self.assertEqual((st["result"], st["folders"], st["skipped"]), (OK, 128, 1))
        self.check_tools()

    def test_stopping_the_download_stops_the_writer(self):
        (self.top / "big.bin").write_bytes(random.Random(1).randbytes(3_000_000))
        self.assertEqual(self.write(stop=1_000_000)["result"], ERR_SINK)
        self.assertLess(self.out.stat().st_size, 1_100_000)
        self.assertFalse(zipfile.is_zipfile(self.out))

    def test_running_out_of_descriptors_is_an_error(self):
        for i in range(3):
            (self.top / str(i) / "a" / "b" / "c").mkdir(parents=True)
            (self.top / str(i) / "a" / "b" / "c" / "f").write_text("x")
        r = subprocess.run(["sh", "-c", 'ulimit -n 7; exec "$0" "$@"', BIN, "write", str(self.home),
                            str(self.top), "1000", "Project", str(self.out)],
                           capture_output=True, text=True, timeout=30)
        self.assertIn(f"result={ERR_READ} ", r.stdout, "a full descriptor table must not look like skipped files")

    def test_disk_errors_while_listing_end_the_zip(self):
        # A failing disk or a dropped network mount must not look like the end of a folder
        # or a skipped file: the ZIP would be complete-looking but miss files.
        for i in range(6):
            (self.top / f"{i}.txt").write_text(str(i))
        (self.top / "sub").mkdir()
        (self.top / "sub" / "x.txt").write_text("x")
        env = dict(os.environ, RX_ZIP_READDIR_FAIL_AFTER="4")
        self.assertEqual(self.run_bin("write", self.home, self.top, 1000, "Project", self.out,
                                      env=env)["result"], ERR_READ)
        self.assertEqual(self.run_bin("scan", self.home, self.top, 1000, env=env)["result"], ERR_READ)
        self.assertFalse(zipfile.is_zipfile(self.out))
        for err in (errno.EIO, errno.ESTALE, errno.ENOTCONN):
            env = dict(os.environ, RX_ZIP_STAT_FAIL="3.txt", RX_ZIP_STAT_ERRNO=str(err))
            st = self.run_bin("write", self.home, self.top, 1000, "Project", self.out, env=env)
            self.assertEqual(st["result"], ERR_READ, errno.errorcode[err])
        # A file removed between listing and reading is just left out.
        env = dict(os.environ, RX_ZIP_STAT_FAIL="3.txt", RX_ZIP_STAT_ERRNO=str(errno.ENOENT))
        st = self.run_bin("write", self.home, self.top, 1000, "Project", self.out, env=env)
        self.assertEqual((st["result"], st["files"], st["skipped"]), (OK, 6, 1))
        self.check_tools()

    def test_files_that_change_while_being_read(self):
        grow, shrink = self.top / "grow.log", self.top / "shrink.log"
        grow.write_bytes(b"g" * 2_000_000)
        shrink.write_bytes(b"s" * 30_000_000)
        stop = threading.Event()

        def churn():
            with open(grow, "ab") as g:
                while not stop.is_set():
                    g.write(b"g" * 200_000)
                    g.flush()
                    os.truncate(shrink, 1000)
                    os.truncate(shrink, 30_000_000)
                    if g.tell() > 200_000_000:
                        os.truncate(grow, 2_000_000)
        t = threading.Thread(target=churn)
        t.start()
        try:
            for _ in range(8):
                st = self.write()
                self.assertEqual(st["result"], OK)
                self.assertLessEqual(st["read"], st["bytes"], "read past the size the file had when opened")
                self.check_tools()
        finally:
            stop.set()
            t.join()

    def test_more_than_65535_entries(self):
        for d in range(70):
            (self.top / str(d)).mkdir()
            for i in range(1000):
                open(self.top / str(d) / str(i), "w").close()
        st = self.write(max_items=200_000)
        self.assertEqual((st["result"], st["files"], st["folders"]), (OK, 70_000, 70))
        with zipfile.ZipFile(self.out) as z:
            self.assertEqual(len(z.namelist()), 70_071)
        if shutil.which("unzip"):
            r = subprocess.run(["unzip", "-tqq", str(self.out)], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)

    def test_past_4_gib(self):
        if not BIG:
            self.skipTest("run with --big")
        four = 1 << 32
        with open(self.top / "zeros.raw", "wb") as f:    # big file, small once packed
            f.truncate(four + 12345)
        with open(self.top / "movie.mp4", "wb") as f:    # big once packed too
            f.truncate(four + 54321)
        with open(self.top / "almost.mp4", "wb") as f:   # just small enough for plain sizes
            f.truncate(0xFFC00000 - 1)
        with open(self.top / "nearly.mp4", "wb") as f:   # could grow past 4 GiB, so ZIP64
            f.truncate(four - 1)
        (self.top / "after.txt").write_text("after")
        (self.top / "zz").mkdir()
        (self.top / "zz" / "last.txt").write_text("last")
        self.assertEqual(self.write()["result"], OK)
        self.check_tools()
        with zipfile.ZipFile(self.out) as z:
            self.assertEqual(z.getinfo("Project/zeros.raw").file_size, four + 12345)
            self.assertEqual(z.getinfo("Project/movie.mp4").file_size, four + 54321)
            self.assertGreater(z.getinfo("Project/movie.mp4").compress_size, four)
            self.assertLess(z.getinfo("Project/almost.mp4").compress_size, 0xFFFFFFFF)
            self.assertEqual(z.read("Project/after.txt"), b"after")
            self.assertEqual(z.read("Project/zz/last.txt"), b"last")


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--bin", required=True)
    ap.add_argument("--big", action="store_true")
    opts, rest = ap.parse_known_args()
    BIN, BIG = str(Path(opts.bin).resolve()), opts.big
    unittest.main(argv=[sys.argv[0], *rest], verbosity=2)
