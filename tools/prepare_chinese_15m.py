"""Build the two private 15M archives from pinned Q8 exports and v1 reading data."""

import argparse
import gzip
import hashlib
import io
import json
from pathlib import Path
import tarfile
import tempfile


def checked(data, digest, name):
    if hashlib.sha256(data).hexdigest() != digest:
        raise ValueError(f"Unexpected SHA-256 for {name}")
    return data


def encode(value):
    return (json.dumps(value, indent=2) + "\n").encode()


def prepare(folder, locale, archive_hash, weight_hash):
    cn = locale == "cn"
    parent = f"zh-{locale}-30m.v1.q8_0"
    name = f"zh-{locale}-15m.v1.q8_0"
    weights = name + ".gguf"
    archive = parent + ".tar.gz"
    files = {weights: checked((folder / weights).read_bytes(), weight_hash, weights)}

    # Copy only checked, non-weight assets. Never unpack a parent path on disk.
    raw = checked((folder / archive).read_bytes(), archive_hash, archive)
    with tarfile.open(fileobj=io.BytesIO(raw), mode="r:gz") as source:
        def read(path):
            return source.extractfile(parent + "/" + path).read()

        meta = json.loads(read("model.json"))
        for path, digest in meta["sha256"].items():
            if path not in (meta["weights"], "MODEL_CARD.md"):
                files[path] = checked(read(path), digest, path)

    settings = json.loads(files[meta["settings"]])
    settings["architecture"] = {
        "d_model" if cn else "d": 320, "layers": 8, "heads": 5, "ffn": 1248 if cn else 1024
    }
    files[meta["settings"]] = encode(settings)
    if cn:
        card = ("# Simplified Chinese · Pinyin 15M\n\n"
                "The model uses toneless Pinyin, the Simplified pronunciation tables "
                "and the preceding field text. Training completed 424,773 updates.")
    else:
        card = ("# Traditional Chinese · Pinyin and Zhuyin 15M\n\n"
                "Both methods use one Taiwan character model and reading table. "
                "The base model completed 423,214 updates followed by 40,710 updates "
                "on Taiwan text, chat, human dialogue and native requests.")
        meta["input_method"] = "pinyin,zhuyin"
    files["MODEL_CARD.md"] = (
        card + "\n\nFull Keyboard for Steam Frame runs this Q8_0 model offline. "
        "It shows up to five initial choices and can expand the list to 50. "
        "The decoder can commit a prefix of a long reading before conversion ends. "
        "Names, uncommon readings and ambiguous phrases may need correction.\n\n"
        "Use the supplied vocabulary, reading data and decoder settings together. "
        "The model license is in [LICENSE](LICENSE). See "
        "[third-party credits](notices/ATTRIBUTIONS.md) for the data sources.\n"
    ).encode()
    meta.update(id=f"zh-{locale}-15m", weights=weights,
                parameters=14_971_840 if cn else 15_007_360,
                initial_candidates=5, max_candidates=50)
    meta["sha256"] = {k: hashlib.sha256(v).hexdigest() for k, v in sorted(files.items())}
    files["model.json"] = encode(meta)

    # Stable order, permissions, headers and timestamps for the build pins.
    target = folder / (name + ".tar.gz")
    with tempfile.TemporaryDirectory(dir=folder) as tmp:
        path = Path(tmp) / target.name
        with path.open("wb") as raw_out, gzip.GzipFile(
            filename="", mode="wb", fileobj=raw_out, mtime=0, compresslevel=6
        ) as gz, tarfile.open(fileobj=gz, mode="w", format=tarfile.USTAR_FORMAT) as out:
            for key, data in sorted(files.items()):
                entry = tarfile.TarInfo(name + "/" + key)
                entry.size = len(data)
                out.addfile(entry, io.BytesIO(data))
        digest = hashlib.sha256(path.read_bytes()).hexdigest()
        if target.exists():
            checked(target.read_bytes(), digest, target.name)
        else:
            target.hardlink_to(path)
        print(digest, target.name)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("folder", type=Path)
    args = parser.parse_args()
    prepare(args.folder, "cn",
            "00f980dad898f0264911f81b98d4efdf8df2f4d87b7ff5b8eab1662de3e4801c",
            "815c3fb9f86ee90de968adcb3e8499ff5fba05fcf6d2c7fb9f24a9771af6573d")
    prepare(args.folder, "tw",
            "5f49e9874850e03382fdf85d0191f92ad01fef4675e65237c895b5490245f9b2",
            "78962c6797eb118d61b51674fa15f99d40797a7710d920ea1d07c6ccc08a8e94")
