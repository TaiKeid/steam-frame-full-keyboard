"""Exercise the package gate with the real host decoder and recomputed release hashes."""
import io
import json
from pathlib import Path
import shutil
import sys
import tarfile
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import chinese_release as release


def check(decoder, source, folder):
    installed = folder / "installed"
    manifest = {"tag": "v1.2.0", "archives": {}}

    def repack(name):
        root = installed / name
        archive = folder / (name + ".tar.gz")
        with tarfile.open(archive, "w:gz", compresslevel=1) as bundle:
            for path in sorted(root.rglob("*")):
                rel = path.relative_to(root)
                if path.is_file() and str(rel) not in ("NOTICES.md", "MASSIVE-NOTICE.md"):
                    data = path.read_bytes()
                    item = tarfile.TarInfo(f"{name}/{rel}")
                    item.size = len(data)
                    bundle.addfile(item, io.BytesIO(data))
        manifest["archives"][name] = release.sha(archive.read_bytes())
        (folder / "release.json").write_text(json.dumps(manifest))

    for name in release.PACKS:
        root = installed / name
        shutil.copytree(source / name, root)
        shutil.copyfile(root / "notices/ATTRIBUTIONS.md", root / "NOTICES.md")
        shutil.copyfile(root / "notices/MASSIVE-NOTICE.md", root / "MASSIVE-NOTICE.md")
        repack(name)
    release.verify(folder, installed, decoder)

    # Keep the pack internally consistent. Each trial changes one setting
    # and rebuilds both hashes. Only the production loader checks the rules.
    cn, tw = release.PACKS
    trials = [
        (cn, "width", 128),
        (cn, "context", 1),
        (cn, "context", "40"),
        (tw, "context", 41),
        (cn, "decoder.maximum_syllable_letters", 4),
        (cn, "decoder.guided", False),
        (cn, "decoder.erhua_suffix", "er"),
        (cn, "decoder.punctuation", "。"),
        (cn, "decoder.normalization", "lowercase"),
        (cn, "decoder.phrase_readings", "all readings"),
        (cn, "decoder.prefix_costs.attested", 0),
        (cn, "decoder.prefix_costs.rare", 1.5),
        (cn, "decoder.final_costs.default", 1),
        (cn, "decoder.final_costs.attested", 1.5),
        (cn, "decoder.final_costs.rare", "3"),
        (cn, "decoder.beam", 128.5),
        (cn, "decoder.boundary_weight", "0.33"),
    ]
    missing = object()
    for key in ("decoder.reading", "decoder.channel"):
        for invalid in (missing, None, "automatic", "0.5", False, float("nan"), float("inf")):
            trials.append((tw, key, invalid))
    trials.extend([(tw, "decoder.boundary", None), (tw, "decoder.boundary", 1.1)])

    def check_setting(name, key, value, *, valid):
        root = installed / name
        settings = root / "settings.json"
        original = settings.read_bytes()
        model = root / "model.json"
        metadata = model.read_bytes()
        config = json.loads(original)
        target = config
        *path, leaf = key.split(".")
        for part in path:
            target = target[part]
        if value is missing:
            del target[leaf]
        else:
            target[leaf] = value
        settings.write_text(json.dumps(config))
        meta = json.loads(metadata)
        meta["sha256"]["settings.json"] = release.sha(settings.read_bytes())
        model.write_text(json.dumps(meta))
        repack(name)
        release.verify_files(folder, installed)
        try:
            release.verify(folder, installed, decoder)
        except ValueError as error:
            if valid or "Host conversion check failed" not in str(error):
                raise
        else:
            if not valid:
                raise AssertionError(f"{name} accepted incompatible {key}={value!r}")
        settings.write_bytes(original)
        model.write_bytes(metadata)
        repack(name)

    for name, key, value in trials:
        check_setting(name, key, value, valid=False)
    # An intentional zero or a new finite weight may legitimately change rankings.
    for key, updated in (("decoder.reading", 0.8), ("decoder.channel", 0.75)):
        for value in (0, updated):
            check_setting(tw, key, value, valid=True)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        check(Path(sys.argv[1]), Path(sys.argv[2]), Path(tmp))
