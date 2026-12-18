#!/usr/bin/env python3
"""Fetch one published Full Keyboard model release and check the installed pair."""
import argparse
import hashlib
from http.client import HTTPException
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tarfile
import tempfile
from urllib.request import Request, urlopen

REPO = "TaiKeid/steam-frame-full-keyboard-models"
PACKS = ("zh-cn-15m.v1.q8_0", "zh-tw-15m.v1.q8_0")


def github(endpoint, binary=False):
    accept = "application/octet-stream" if binary else "application/vnd.github+json"
    request = Request(f"https://api.github.com/repos/{REPO}/releases/{endpoint}",
                      headers={"Accept": accept})
    try:
        with urlopen(request, timeout=180) as response:
            return response.read()
    except (OSError, HTTPException):
        # Asset redirects can include signed URLs. Report only the public endpoint.
        raise ValueError(f"Cannot fetch {REPO} release endpoint {endpoint}.") from None


def sha(data):
    return hashlib.sha256(data).hexdigest()


def pack_files(archive, name):
    files = {}
    with tarfile.open(archive, "r:gz") as bundle:
        for item in bundle:
            parts = item.name.split("/")
            if (parts[0] != name or any(p in ("", ".", "..") for p in parts)
                    or not (item.isfile() or item.isdir())):
                raise ValueError(f"Invalid member in {name}")
            if item.isdir():
                continue
            path = "/".join(parts[1:])
            if not path or path in files or not item.size:
                raise ValueError(f"Invalid or empty file in {name}")
            files[path] = sha(bundle.extractfile(item).read())
        meta = json.load(bundle.extractfile(f"{name}/model.json"))

    required = {"LICENSE", "reading-table-LICENSE.txt", "notices/ATTRIBUTIONS.md",
                "notices/MASSIVE-LICENSE.txt", "notices/MASSIVE-NOTICE.md",
                "MODEL_CARD.md", f"{name}.gguf", "vocab.json", "settings.json"}
    if name == PACKS[0]:
        required.update({"reading-table.tsv", "pronunciation.json", "notices/Unicode-Unihan-LICENSE.txt",
                         "notices/pinyin-data-LICENSE.txt", "notices/phrase-pinyin-data-LICENSE.txt"})
    else:
        required.add("reading-table.txt")
    if (meta["vocabulary"] != "vocab.json" or meta["settings"] != "settings.json"
            or meta["reading_table"] != ("reading-table.tsv" if name == PACKS[0] else "reading-table.txt")
            or (name == PACKS[0] and meta["pronunciation"] != "pronunciation.json")
            or {path for path in files if path.endswith(".gguf")} != {f"{name}.gguf"}
            or meta["id"] != name.split(".")[0] or meta["version"] != 1 or meta["precision"] != "Q8_0"
            or meta["weights"] != f"{name}.gguf" or not required.issubset(files)
            or meta["sha256"] != {k: v for k, v in files.items() if k != "model.json"}):
        raise ValueError(f"Incomplete or incompatible pack or invalid file hashes in {name}")
    return files


def fetch(folder):
    release = json.loads(github("latest"))
    tag = release["tag_name"]
    if release["draft"] or release["prerelease"] or not re.fullmatch(r"v[0-9]+\.[0-9]+\.[0-9]+", tag):
        raise ValueError("Expected a published stable model release")
    # Resolve latest once. Asset IDs keep the pair together if another release appears.
    assets = {item["name"]: item for item in release["assets"]}

    def download(filename):
        asset = assets[filename]
        data = github(f"assets/{int(asset['id'])}", binary=True)
        if len(data) != asset["size"] or (asset.get("digest") and asset["digest"] != "sha256:" + sha(data)):
            raise ValueError(f"GitHub asset mismatch for {filename}")
        return data

    sums = download("SHA256SUMS").decode().splitlines()
    manifest = {"tag": tag, "archives": {}}
    folder.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=folder) as tmp:
        stage = Path(tmp)
        for name in PACKS:
            filename = name + ".tar.gz"
            data = download(filename)
            digest = sha(data)
            if [line.split() for line in sums if line.endswith(filename)] != [[digest, filename]]:
                raise ValueError(f"Release SHA256SUMS mismatch for {filename}")
            archive = stage / filename
            archive.write_bytes(data)
            pack_files(archive, name)
            manifest["archives"][name] = digest
        (stage / "release.json").write_text(json.dumps(manifest, indent=2) + "\n")
        for filename in [*(name + ".tar.gz" for name in PACKS), "release.json"]:
            os.replace(stage / filename, folder / filename)
    print(f"Full Keyboard Chinese models {tag}")
    for name, digest in manifest["archives"].items():
        print(f"{digest}  {name}.tar.gz")


def verify_files(folder, installed):
    manifest = json.loads((folder / "release.json").read_text())
    if {item.name for item in installed.iterdir()} != set(PACKS):
        raise ValueError("Expected exactly the two offline Chinese packs")
    for name in PACKS:
        archive = folder / (name + ".tar.gz")
        if sha(archive.read_bytes()) != manifest["archives"][name]:
            raise ValueError(f"Model archive changed during build: {name}")
        expected = pack_files(archive, name)
        expected["NOTICES.md"] = expected["notices/ATTRIBUTIONS.md"]
        expected["MASSIVE-NOTICE.md"] = expected["notices/MASSIVE-NOTICE.md"]
        root = installed / name
        actual = {p.relative_to(root).as_posix(): sha(p.read_bytes())
                  for p in root.rglob("*") if p.is_file()}
        if actual != expected or root.is_symlink() or any(p.is_symlink() for p in root.rglob("*")):
            raise ValueError(f"Installed files differ from the released model and notices: {name}")
    return manifest["tag"]


def verify(folder, installed, decoder):
    tag = verify_files(folder, installed)
    # Use a host executable, never the ARM module from the keyboard package.
    try:
        subprocess.run([decoder, "--check-release", *(installed / name for name in PACKS)],
                       check=True, timeout=120)
    except (OSError, subprocess.SubprocessError):
        raise ValueError(f"Host conversion check failed for model release {tag}") from None
    print(f"Verified both offline Chinese packs and notices for {tag}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path)
    parser.add_argument("--check-installed", type=Path)
    parser.add_argument("--decoder", type=Path, help="host chinese-search-tests executable")
    args = parser.parse_args()
    if bool(args.decoder) != bool(args.check_installed):
        parser.error("--check-installed and --decoder must be supplied together")
    try:
        if args.check_installed:
            verify(args.folder, args.check_installed, args.decoder)
        else:
            fetch(args.folder)
    except (KeyError, TypeError, ValueError, OSError, tarfile.TarError) as exc:
        sys.exit(f"Chinese model release error: {exc}")
