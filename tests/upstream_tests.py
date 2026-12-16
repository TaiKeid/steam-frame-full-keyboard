"""Offline regression checks for tools/check-upstream.sh."""
import hashlib
import importlib.util
from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location("check_upstream", ROOT / "tools/check_upstream.py")
check = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(check)


def status(rows, name):
    return next(line.split()[-1] for line in rows if line.startswith(name + " "))


class UpstreamTests(unittest.TestCase):
    def setUp(self):
        # Even new checks must never make a live request in this suite.
        self.real_query = check.query
        fake = patch.object(check, "query", return_value=b"")
        self.query = fake.start()
        self.addCleanup(fake.stop)

    def test_numbered_tags_and_annotated_releases(self):
        self.query.return_value = (
            f"{'a' * 40}\trefs/tags/v1.9.9\n"
            f"{'b' * 40}\trefs/tags/v1.10.0\n"
            f"{'c' * 40}\trefs/tags/v1.10.0^{{}}\n"
            f"{'d' * 40}\trefs/tags/v2.0.0-rc1\n"
            f"{'e' * 40}\trefs/tags/continuous\n"
            f"{'f' * 40}\trefs/tags/build/9.9.9\n").encode()
        self.assertEqual(check.release("repo"), ("v1.10.0", "c" * 40))

    def test_split_packages_and_architectures(self):
        def package(name, arch="x86_64"):
            if name == "libibus":
                return "0.0-1"
            if name == "fcitx5-mozc":
                return check.pin("tools/fetch-mozc.sh", r"^version=(\S+)")
            return check.pin(f"scripts/simulator-appimage/{name}.sha256",
                             rf"^# {name}-(\S+)-{arch}\.pkg\.tar\.")

        self.query.return_value = b"<title>fcitx5-mozc 0.0.0-1</title>"
        with patch.object(check, "arch_package", side_effect=package):
            rows = list(check.packages())
        for name in ("ibus", "anthy", "ibus-table-chinese"):
            self.assertEqual(status(rows, name), "current")
        self.assertEqual(status(rows, "libibus"), "CHECK")
        self.assertEqual(status(rows, "Mozc server (host)"), "current")
        self.assertEqual(status(rows, "Mozc server (Frame)"), "CHECK")

    def test_arch_requires_the_requested_package_and_architecture(self):
        self.query.return_value = b'{"pkgname":"ibus","arch":"x86_64","pkgver":"1.5.35","pkgrel":"2"}'
        self.assertEqual(check.arch_package("ibus"), "1.5.35-2")
        self.assertFalse(check.arch_package("libibus"))
        self.assertFalse(check.arch_package("ibus", "any"))
        self.query.return_value = b"<html>try again later</html>"
        self.assertFalse(check.arch_package("ibus"))

    def test_mozc_arm_compares_the_whole_package_version(self):
        pinned = check.pin("tools/fetch-mozc.sh", r"^version=(\S+)")
        for token, expected in [(pinned, "current"), (pinned + ".1", "CHECK"),
                                (pinned + ".2", "CHECK"), ("1:" + pinned, "CHECK"),
                                (pinned + ".bad", "CHECK"), (pinned + "rc1", "CHECK")]:
            with self.subTest(token=token):
                self.query.return_value = f"<h1>fcitx5-mozc {token}</h1>".encode()
                result = next(check.packages())
                self.assertEqual(result.split()[-1], expected)
                malformed = token.endswith((".bad", "rc1"))
                self.assertEqual(result.split()[-2], "unavailable" if malformed else token)

    def test_hangul_uses_the_built_simulator_when_present(self):
        with tempfile.TemporaryDirectory() as directory:
            manifest = Path(directory) / "BUNDLED.txt"
            self.assertTrue(check.hangul(manifest).endswith("SKIPPED"))
            manifest.write_text("libhangul.so.1: libhangul 0.2.0-1.2, LGPL\n")
            self.query.return_value = f"{'a' * 40}\trefs/tags/libhangul-0.2.0\n".encode()
            self.assertTrue(check.hangul(manifest).endswith("current"))

    def test_protocol_content_and_failed_fetches(self):
        path = "third_party/wayland-protocols/ext-data-control-v1.xml"
        self.query.return_value = (ROOT / path).read_bytes()
        with patch.object(check, "release", return_value=("9.99", "a" * 40)):
            rows = list(check.protocols())
        self.assertEqual(status(rows, "Wayland ext-data-control XML"), "current")
        self.assertEqual(status(rows, "wlroots data-control XML"), "CHECK")
        self.assertEqual(status(rows, "Gamescope IME XML"), "CHECK")
        self.query.return_value = b""
        for line in check.protocols():
            self.assertIn("unavailable", line)
            self.assertNotIn(hashlib.sha256(b"").hexdigest()[:12], line)

    def test_appimage_release_requires_each_asset_digest(self):
        tag = check.pin("docs/simulator.md", r"type2-runtime/releases/tag/(\d+)")
        sha = check.pin("docs/simulator.md", r"runtime-x86_64`, SHA-256 `" + check.DIGEST)
        release = {"tag_name": tag, "assets": [
            {"name": "runtime-x86_64", "digest": "sha256:" + sha},
            {"name": "runtime-aarch64", "digest": "sha256:" + "0" * 64}]}
        with patch.object(check, "release", return_value=(tag, "a" * 40)), \
                patch.object(check, "metadata", return_value=release):
            rows = list(check.appimages())
            self.assertEqual(status(rows, "AppImage runtime-x86_64"), "current")
            self.assertEqual(status(rows, "AppImage runtime-aarch64"), "CHECK")
            release["assets"] = []
            self.assertEqual(status(list(check.appimages()), "AppImage runtime-x86_64"), "CHECK")

    def test_unavailable_upstreams_are_never_current(self):
        self.query.return_value = b"[]"
        rows = [line for group in (check.engines, check.protocols, check.models,
                                   check.packages, check.appimages, check.dictionaries)
                for line in group()]
        for name in ("GGML", "McBopomofo", "FrequencyWords", "jieba", "LDNOOBW", "pypinyin"):
            self.assertEqual(status(rows, name), "CHECK")
        for line in rows:
            if line.startswith("libhangul") and line.endswith("SKIPPED"):
                continue
            self.assertTrue(line.endswith("CHECK"), line)

    def test_matching_hash_prefix_does_not_hide_a_change(self):
        pin = check.pin("tools/build_chinese_ranks.py", '^MCBOPOMOFO_COMMIT = "' + check.COMMIT)
        other = pin[:-1] + ("1" if pin[-1] == "0" else "0")
        with patch.object(check, "release", return_value=("3.1.1", other)):
            self.assertEqual(status(list(check.dictionaries()), "McBopomofo"), "CHECK")

    def test_ggml_comes_from_the_whisper_revision(self):
        self.query.return_value = (b"set(GGML_VERSION_MAJOR 1)\nset(GGML_VERSION_MINOR 10)\n"
                                   b"set(GGML_VERSION_PATCH 2)\n")
        self.assertEqual(check.ggml_version("v1.9.6"), "1.10.2")
        self.assertTrue(self.query.call_args.args[-1].endswith("/whisper.cpp/v1.9.6/ggml/CMakeLists.txt"))
        self.query.return_value = b"set(GGML_VERSION_MAJOR 1)"
        self.assertEqual(check.ggml_version("main"), "")

    def test_private_release_is_opt_in_and_metadata_only(self):
        self.assertTrue(check.chinese_packs(False).endswith("SKIPPED"))
        self.query.assert_not_called()
        version = check.pin("cmake/chinese-models.cmake", r'model_tag STREQUAL "(v[\d.]+)"')
        self.query.return_value = (version + "\n").encode()
        self.assertTrue(check.chinese_packs(True).endswith("current"))
        command = self.query.call_args.args
        self.assertEqual(command[:2], ("gh", "api"))
        self.assertTrue(command[-3].endswith("/releases/latest"))
        self.assertEqual(command[-2:], ("--jq", ".tag_name"))
        self.query.return_value = b""
        self.assertTrue(check.chinese_packs(True).endswith("CHECK"))

    def test_network_failure_returns_no_data(self):
        with patch.object(check.subprocess, "check_output", side_effect=subprocess.TimeoutExpired("git", 25)):
            self.assertEqual(self.real_query("git"), b"")


if __name__ == "__main__":
    unittest.main()
