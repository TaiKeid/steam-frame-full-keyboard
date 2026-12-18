"""Offline release selection, pack validation and installed-layout tests."""
import hashlib
import io
import json
from pathlib import Path
import sys
import tarfile
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import chinese_release as release


def archive(name, missing=None):
    cn = name == release.PACKS[0]
    files = {f"{name}.gguf", "LICENSE", "MODEL_CARD.md", "reading-table-LICENSE.txt",
             "vocab.json", "settings.json", "notices/ATTRIBUTIONS.md",
             "notices/MASSIVE-LICENSE.txt", "notices/MASSIVE-NOTICE.md"}
    table = "reading-table.tsv" if cn else "reading-table.txt"
    files.add(table)
    if cn:
        files.update({"pronunciation.json", "notices/Unicode-Unihan-LICENSE.txt",
                      "notices/phrase-pinyin-data-LICENSE.txt", "notices/pinyin-data-LICENSE.txt"})
    files.discard(missing)
    meta = dict(id=name.split(".")[0], version=1, precision="Q8_0", weights=f"{name}.gguf",
                reading_table=table, vocabulary="vocab.json", settings="settings.json",
                pronunciation="pronunciation.json",
                sha256={key: hashlib.sha256(key.encode()).hexdigest() for key in files})
    data = io.BytesIO()
    with tarfile.open(fileobj=data, mode="w:gz") as tar:
        for key in sorted(files | {"model.json"}):
            content = json.dumps(meta).encode() if key == "model.json" else key.encode()
            item = tarfile.TarInfo(f"{name}/{key}")
            item.size = len(content)
            tar.addfile(item, io.BytesIO(content))
    return data.getvalue()


class ReleaseTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.folder = Path(tmp.name) / "release"
        self.installed = Path(tmp.name) / "installed"

    def fetch(self, missing=None, corrupt=False):
        blobs = {name + ".tar.gz": archive(name, missing) for name in release.PACKS}
        blobs["SHA256SUMS"] = "".join(
            f"{hashlib.sha256(data).hexdigest()}  {key}\n" for key, data in blobs.items()).encode()
        if corrupt:
            blobs["SHA256SUMS"] = blobs["SHA256SUMS"].replace(b"zh-cn", b"other")
        assets = [dict(id=i, name=k, size=len(v), digest="sha256:" + hashlib.sha256(v).hexdigest())
                  for i, (k, v) in enumerate(blobs.items(), 1)]
        responses = {"latest": json.dumps(dict(tag_name="v1.2.0", draft=False,
                                                prerelease=False, assets=assets)).encode()}
        responses.update({f"assets/{a['id']}": blobs[a["name"]] for a in assets})

        def public_download(request, timeout):
            prefix = f"https://api.github.com/repos/{release.REPO}/releases/"
            self.assertTrue(request.full_url.startswith(prefix))
            key = request.full_url[len(prefix):]
            self.assertIsNone(request.get_header("Authorization"))
            self.assertEqual(request.get_header("Accept"), "application/vnd.github+json"
                             if key == "latest" else "application/octet-stream")
            return io.BytesIO(responses.pop(key))

        with patch.object(release, "urlopen", side_effect=public_download):
            release.fetch(self.folder)
        self.assertFalse(responses)

    def test_download_failure_does_not_print_redirect(self):
        with patch.object(release, "urlopen", side_effect=OSError("private redirect")):
            with self.assertRaisesRegex(ValueError, "Cannot fetch") as error:
                release.github("assets/1", binary=True)
        self.assertNotIn("private redirect", str(error.exception))

    def test_latest_and_layout(self):
        self.fetch()
        self.assertEqual(json.loads((self.folder / "release.json").read_bytes())["tag"], "v1.2.0")
        for pack in release.PACKS:
            root = self.installed / pack
            with tarfile.open(self.folder / (pack + ".tar.gz")) as tar:
                for member in tar:
                    dest = self.installed / member.name
                    dest.parent.mkdir(parents=True, exist_ok=True)
                    dest.write_bytes(tar.extractfile(member).read())
            for dest, src in [("NOTICES.md", "ATTRIBUTIONS.md"), ("MASSIVE-NOTICE.md", "MASSIVE-NOTICE.md")]:
                (root / dest).write_bytes((root / "notices" / src).read_bytes())
        release.verify_files(self.folder, self.installed)
        for path in ("LICENSE", "NOTICES.md", "MASSIVE-NOTICE.md", "notices/ATTRIBUTIONS.md", pack + ".gguf"):
            target = root / path
            saved = target.read_bytes()
            target.unlink()
            with self.assertRaises(ValueError):
                release.verify_files(self.folder, self.installed)
            target.write_bytes(saved)

    def test_bad_release_cannot_replace_or_reuse_an_old_pair(self):
        self.fetch()
        previous = (self.folder / "release.json").read_bytes()
        for missing in ("LICENSE", "notices/ATTRIBUTIONS.md", "reading-table-LICENSE.txt", "pronunciation.json"):
            with self.assertRaises(ValueError):
                self.fetch(missing=missing)
        with self.assertRaises(ValueError):
            self.fetch(corrupt=True)
        with patch.object(release, "github", side_effect=ValueError("unavailable")):
            with self.assertRaises(ValueError):
                release.fetch(self.folder)
        self.assertEqual((self.folder / "release.json").read_bytes(), previous)


if __name__ == "__main__":
    unittest.main()
