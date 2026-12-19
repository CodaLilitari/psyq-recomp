"""Offline Windows update tests with synthetic GitHub responses and in-memory ZIPs."""
from __future__ import annotations

from contextlib import redirect_stderr, redirect_stdout
import hashlib
import io
import json
import os
from pathlib import Path
import stat
import sys
import tempfile
import unittest
from unittest.mock import patch
import urllib.request
import zipfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import psxupdate as update  # noqa: E402

PROJECT = "ExamplePort"
TAG = "v0.3.1"
NAME = PROJECT + "-US-win64.zip"
REPO = f"CodaLilitari/{PROJECT}"
API = f"https://api.github.com/repos/{REPO}/releases/latest"
URL = f"https://github.com/{REPO}/releases/download/{TAG}/{NAME}"


def sha(data):
    return hashlib.sha256(data).hexdigest()


def package(*, tag=TAG, project=PROJECT, extra=None, omit=None, broken_version=False):
    # Build a synthetic app receipt independently from the updater.
    files = {
        "Start here.txt": b"Instructions",
        PROJECT + ".exe": b"synthetic launcher",
        "app/edition.txt": project.encode(),
        "app/release.txt": tag.encode(),
        "app/setup_game.py": b"setup",
        "app/psxupdate.py": b"check",
        "app/disc_setup.py": b"disc",
        "app/python/python.exe": b"python",
        "app/cc/bin/clang.exe": b"compiler",
        "app/engine/SDL3.dll": b"SDL",
        "app/engine/objects.json": b"{}",
        "app/data/disc-us.json": b"{}",
        "app/psyq-recomp/recomp/psxrecomp.py": b"recompiler",
        "app/engine/empty.txt": b"",
    }
    if omit is not None:
        del files[omit]
    records = [(key[4:], sha(files[key])) for key in sorted(files) if key.startswith("app/")]
    files["app/version.txt"] = (("0" * 64 if broken_version else sha(json.dumps(records).encode())) + "\n").encode()
    result = io.BytesIO()
    with zipfile.ZipFile(result, "w", compression=zipfile.ZIP_DEFLATED) as z:
        for key, value in files.items():
            z.writestr(PROJECT + "/" + key, value)
        if extra is not None:
            z.writestr(extra, b"unexpected")
    return result.getvalue()


class Updates(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve() / "test installation é"
        self.app = self.root / "current" / "app"
        self.app.mkdir(parents=True)
        (self.app / "edition.txt").write_text(PROJECT, encoding="ascii")
        (self.app / "release.txt").write_bytes(b"v0.3.0\n")
        self.profile = self.root / "profile"
        self.stamp = self.profile / PROJECT / "us" / "last-update-check"
        self.sibling = self.root / (PROJECT + "-" + TAG)
        self.use_package(package())
        self.urls = []
        # No real requests or settings. Refuse any unexpected URL in the fake transport.
        for context in (
            patch.dict(os.environ, LOCALAPPDATA=str(self.profile)),
            patch.object(update, "PROJECT", PROJECT),
            patch.object(update, "APP", self.app),
            patch.object(update, "fetch", side_effect=self.fake_fetch),
            patch.object(urllib.request, "build_opener", side_effect=AssertionError("No network allowed")),
        ):
            context.start()
            self.addCleanup(context.stop)

    def use_package(self, data):
        self.data = data
        self.asset = {"name": NAME, "state": "uploaded", "size": len(data),
                      "digest": "sha256:" + sha(data), "browser_download_url": URL}
        self.release = {"tag_name": TAG, "draft": False, "prerelease": False, "assets": [self.asset]}

    def fake_fetch(self, url, timeout):
        self.assertGreater(timeout, 0)
        self.urls.append(url)
        if url == API:
            return io.BytesIO(json.dumps(self.release).encode())
        self.assertEqual(url, URL)
        return io.BytesIO(self.data)

    def cli(self, *args, success=True):
        out, err = io.StringIO(), io.StringIO()
        with redirect_stdout(out), redirect_stderr(err):
            status = update.main(args)
        if success:
            self.assertEqual((status, err.getvalue()), (0, ""), err.getvalue())
            self.assertEqual(len(out.getvalue().splitlines()), 1)
            return out.getvalue().strip()
        self.assertNotEqual(status, 0)
        self.assertEqual(out.getvalue(), "")
        self.assertIn("Update failed:", err.getvalue())
        return err.getvalue()

    def test_check_cooldown_and_manual_bypass(self):
        self.assertEqual(self.cli("--check"), "UPDATE v0.3.1")
        self.assertTrue(self.stamp.is_file())
        self.assertEqual(self.cli("--check"), "SKIP")
        self.assertEqual(self.cli("--check-now"), "UPDATE v0.3.1")
        previous = self.stamp.stat().st_mtime
        with patch.object(update.time, "time", return_value=previous + 86400):
            self.assertEqual(self.cli("--check"), "UPDATE v0.3.1")
        self.assertEqual(self.urls, [API] * 3)
        self.assertFalse(self.sibling.exists())

    def test_current_includes_numeric_ordering(self):
        (self.app / "release.txt").write_text("v0.10.0", encoding="ascii")
        for tag in ("v0.3.1", "v0.10.0"):
            self.release["tag_name"] = tag
            self.assertEqual(self.cli("--check-now"), "CURRENT")
        self.assertEqual(self.urls, [API, API])

    def test_edition_is_bound_before_contacting_the_feed(self):
        (self.app / "edition.txt").write_text("OtherPort", encoding="ascii")
        self.cli("--check", success=False)
        with patch.object(update, "PROJECT", ""):
            self.cli("--check-now", success=False)
        self.assertEqual(self.urls, [])

    def test_failed_checks_do_not_start_cooldown(self):
        with patch.object(update, "fetch", side_effect=TimeoutError("offline")):
            self.assertIn("offline", self.cli("--check", success=False))
        self.assertFalse(self.stamp.exists())
        self.assertEqual(self.cli("--check"), "UPDATE v0.3.1")

    def test_reject_incomplete_or_unstable_releases(self):
        for fields in ({"draft": True}, {"prerelease": True}, {"tag_name": "v0.3.1-rc1"},
                       {"tag_name": "v0.3.1/path"}, {"assets": []}, {"assets": [self.asset, self.asset]}):
            with self.subTest(fields=fields), patch.dict(self.release, fields):
                self.cli("--check-now", success=False)
        for fields in ({"name": "Other.zip"}, {"state": "new"}, {"size": 0}, {"size": True},
                       {"size": update.MAX_DOWNLOAD + 1}, {"digest": None}, {"digest": "sha1:" + "0" * 40},
                       {"browser_download_url": "https://other.invalid/asset"}):
            with self.subTest(fields=fields), patch.dict(self.asset, fields):
                self.cli("--check-now", success=False)
        self.assertFalse(self.stamp.exists())
        self.assertEqual(set(self.urls), {API})

    def test_only_https_github_release_storage_redirects(self):
        handler = update.ReleaseRedirects()
        allowed = "https://release-assets.githubusercontent.com/pkg"
        for src, new in [(API, allowed), (URL, "http://release-assets.githubusercontent.com/pkg"),
                         (URL, "https://other.invalid/file")]:
            with self.subTest(new=new), self.assertRaises(ValueError):
                handler.redirect_request(urllib.request.Request(src), None, 302, "", {}, new)
        redirected = handler.redirect_request(urllib.request.Request(URL), None, 302, "", {}, allowed)
        self.assertEqual(redirected.full_url, allowed)

    def test_install_rechecks_approved_version_and_leaves_profile_and_current_untouched(self):
        self.assertEqual(self.cli("--check"), "UPDATE " + TAG)
        save = self.stamp.parent / "save.mcd"
        save.write_bytes(b"keep the card")
        launcher = self.cli("--install", TAG)
        self.assertEqual(self.urls, [API, API, URL])
        self.assertEqual(launcher, str(self.sibling / (PROJECT + ".exe")))
        self.assertEqual(Path(launcher).read_bytes(), b"synthetic launcher")
        self.assertEqual((self.app / "release.txt").read_bytes(), b"v0.3.0\n")
        self.assertEqual(save.read_bytes(), b"keep the card")
        self.assertEqual(list(self.root.glob(".update-*")), [])

    def test_refuse_stale_confirmation_or_downgrade(self):
        self.cli("--install", "v0.2.0", success=False)
        self.cli("--install", "../bad", success=False)
        self.assertEqual(self.urls, [])
        self.cli("--install", "v0.3.2", success=False)
        self.assertEqual(self.urls, [API])

    def test_existing_destination_is_preserved(self):
        self.sibling.mkdir()
        keep = self.sibling / "keep"
        keep.write_bytes(b"original")
        self.cli("--install", TAG, success=False)
        self.assertEqual(self.urls, [])
        self.assertEqual(self.cli("--check"), "SKIP")
        self.assertIn("already exists", self.cli("--check-now", success=False))
        self.assertEqual(keep.read_bytes(), b"original")

    def test_bad_download_fails_before_opening_zip(self):
        original = self.data
        for self.data in (original[:-1], original + b"!", original[:-1] + b"!"):
            with patch.object(update, "unpack", side_effect=AssertionError("Unexpected extraction")):
                self.cli("--install", TAG, success=False)
            self.assertFalse(self.sibling.exists())
            self.assertEqual(list(self.root.glob(".update-*")), [])

    def test_bad_layout_markers_and_digest_leave_no_install(self):
        for data in (b"not a ZIP", package(tag="v0.3.2"), package(project="OtherPort"),
                     package(broken_version=True), package(omit="app/python/python.exe"),
                     package(omit=PROJECT + ".exe")):
            self.use_package(data)
            self.cli("--install", TAG, success=False)
            self.assertFalse(self.sibling.exists())
            self.assertEqual(list(self.root.glob(".update-*")), [])

    def test_require_plain_files_and_canonical_windows_paths(self):
        link = zipfile.ZipInfo(PROJECT + "/app/link")
        link.external_attr = (stat.S_IFLNK | 0o777) << 16
        for extra in ("wrong/path", f"{PROJECT}/../bad", f"{PROJECT}/app/./extra",
                      f"{PROJECT}/app/NUL.bin", f"{PROJECT}/app/hidden.", f"{PROJECT}/app/AUX ",
                      f"{PROJECT}/app/a:b", f"{PROJECT}/app/RELEASE.txt", link):
            with self.subTest(extra=extra):
                self.use_package(package(extra=extra))
                self.cli("--install", TAG, success=False)
                self.assertFalse(self.sibling.exists())
                self.assertEqual(list(self.root.glob(".update-*")), [])

    def test_limit_expanded_size(self):
        with patch.object(update, "MAX_PAYLOAD", 3):
            self.assertIn("size limit", self.cli("--install", TAG, success=False))
        self.assertFalse(self.sibling.exists())
