"""Compare Full Keyboard's third-party pins with upstream without installing anything."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess

ROOT = Path(__file__).resolve().parents[1]
THIRD_PARTY = "third_party/README.md"
LEXICONS = "swipe/lexicons/README.md"
COMMIT = r"([0-9a-f]{40})"
DIGEST = r"([0-9a-f]{64})"
GITHUB = "https://github.com/"
FDO = "https://gitlab.freedesktop.org/"


def pin(file, pattern):
    match = re.search(pattern, (ROOT / file).read_text(), re.MULTILINE)
    if not match:
        raise ValueError(f"Cannot read pin in {file}: {pattern}")
    return match.group(1)


def query(*args):
    # No interactive Git prompts. In particular, never display gh's diagnostics
    # from the optional private release check.
    try:
        return subprocess.check_output(args, stderr=subprocess.DEVNULL, timeout=25,
                                       env=dict(os.environ, GIT_TERMINAL_PROMPT="0"))
    except (OSError, subprocess.SubprocessError):
        return b""


def fetch(url):
    return query("curl", "-fsSL", "--max-time", "20", "--proto", "=https", url)


def metadata(url):
    try:
        return json.loads(fetch(url))
    except ValueError:
        return None


def head(repo):
    result = query("git", "ls-remote", repo + ".git", "HEAD").split()
    if len(result) == 2 and result[1] == b"HEAD" and re.fullmatch(rb"[a-f0-9]{40}", result[0]):
        return result[0].decode()
    return ""


def release(repo, pattern=r"v?\d+\.\d+\.\d+"):
    # Only numbered releases. GitHub's "latest" for both AppImage projects
    # can be a rolling build called "continuous". Peel signed tags to commits.
    refs = {}
    output = query("git", "ls-remote", "--tags", repo + ".git")
    for line in output.decode(errors="replace").splitlines():
        match = re.fullmatch(COMMIT + r"\s+refs/tags/([^/]+)", line)
        if match:
            refs[match[2]] = match[1]
    tags = [t for t in refs if re.fullmatch(pattern, t)]
    if not tags:
        return "", ""
    tag = max(tags, key=lambda t: tuple(map(int, re.findall(r"\d+", t))))
    return tag, refs.get(tag + "^{}", refs[tag])


def arch_package(name, arch="x86_64"):
    data = metadata(f"https://archlinux.org/packages/extra/{arch}/{name}/json/")
    if not isinstance(data, dict) or data.get("pkgname") != name or data.get("arch") != arch:
        return ""
    if not data.get("pkgver") or not data.get("pkgrel"):
        return ""
    epoch = f"{data['epoch']}:" if data.get("epoch") not in (None, 0, "0") else ""
    return f"{epoch}{data['pkgver']}-{data['pkgrel']}"


def ggml_version(ref):
    if not ref:
        return ""
    source = fetch(f"https://raw.githubusercontent.com/ggml-org/whisper.cpp/{ref}/ggml/CMakeLists.txt")
    parts = dict(re.findall(rb"set\(GGML_VERSION_(MAJOR|MINOR|PATCH)\s+(\d+)\)", source))
    if len(parts) != 3:
        return ""
    return ".".join(parts[k].decode() for k in (b"MAJOR", b"MINOR", b"PATCH"))


def row(name, local, remote, *, matches=None):
    if matches is None:
        matches = local == remote
    state = "current" if local and remote and matches else "CHECK"
    return f"{name:32} {local or 'unavailable':23} {remote or 'unavailable':23} {state}"


def file_row(name, path, url, version="", pinned=""):
    local = hashlib.sha256((ROOT / path).read_bytes()).hexdigest()
    data = fetch(url) if url else b""
    remote = hashlib.sha256(data).hexdigest() if data else ""
    return row(name, f"{pinned} {local[:12]}".strip(), f"{version} {remote[:12]}".strip() if remote else "",
               matches=local == remote)


def engines():
    for name, script, repo in [("whisper.cpp", "whisper", "ggml-org/whisper.cpp"),
                               ("ExecuTorch", "executorch", "pytorch/executorch")]:
        path = f"tools/build-{script}.sh"
        commit = pin(path, "^pinned=" + COMMIT)
        version = pin(path, r"^pinned=\w+ # (v[\d.]+)")
        tag, upstream = release(GITHUB + repo, r"v\d+\.\d+\.\d+")
        yield row(name, f"{version} {commit[:12]}", f"{tag} {upstream[:12]}".strip(),
                  matches=(version, commit) == (tag, upstream))
        if script == "whisper":
            yield row("GGML in whisper.cpp", ggml_version(commit), ggml_version(tag))
    libei = json.loads((ROOT / "third_party/libei/provenance.json").read_text())
    tag, commit = release(libei["upstream"])
    yield row("libei client", libei["version"], tag,
              matches=(libei["version"], libei["commit"]) == (tag, commit))
    version = pin(THIRD_PARTY, r"OpenVR ([\d.]+) header")
    yield row("OpenVR header", "v" + version, release(GITHUB + "ValveSoftware/openvr")[0])
    overlay = pin(THIRD_PARTY, r"frame-perf-overlay at commit\s+`" + COMMIT)
    upstream = head(GITHUB + "sasaken1102r/frame-perf-overlay")
    yield row("frame-perf-overlay", overlay[:12], upstream[:12], matches=overlay == upstream)


def protocols():
    yield file_row("Gamescope IME XML", "third_party/gamescope/gamescope-input-method.xml",
                   "https://raw.githubusercontent.com/ValveSoftware/gamescope/master/"
                   "protocol/gamescope-input-method.xml")
    yield file_row("wlroots data-control XML", "third_party/wlr-protocols/wlr-data-control-unstable-v1.xml",
                   FDO + "wlroots/wlr-protocols/-/raw/master/unstable/wlr-data-control-unstable-v1.xml")
    repo = FDO + "wayland/wayland-protocols"
    tag, _ = release(repo, r"\d+\.\d+(?:\.\d+)?")
    path = "staging/ext-data-control/ext-data-control-v1.xml"
    pinned = pin(THIRD_PARTY, r"wayland-protocols tag `([\d.]+)`")
    yield file_row("Wayland ext-data-control XML", "third_party/wayland-protocols/ext-data-control-v1.xml",
                   f"{repo}/-/raw/{tag}/{path}" if tag else "", tag, pinned)


def models():
    revision = pin("dictation/dictation_helper.py", '^MODEL_REVISION = "' + COMMIT)
    data = metadata("https://huggingface.co/api/models/ggerganov/whisper.cpp")
    latest = data.get("sha") if isinstance(data, dict) else None
    latest = latest if isinstance(latest, str) else ""
    yield row("Whisper models (HF)", revision[:12], latest[:12], matches=revision == latest)
    readme = "third_party/futo-swipe/README.md"
    path = pin(readme, r"`([a-z_]+/model_fp32.pte)`")
    expected = pin(readme, DIGEST)
    actual = hashlib.sha256((ROOT / "third_party/futo-swipe/model_fp32.pte").read_bytes()).hexdigest()
    folder = path.split("/")[0]
    files = metadata(f"https://huggingface.co/api/models/futo-org/futo-swipe/tree/main/{folder}")
    digest = ""
    if isinstance(files, list):
        for item in files:
            if isinstance(item, dict) and item.get("path") == path and isinstance(item.get("lfs"), dict):
                digest = item["lfs"].get("oid") or ""
    yield row("FUTO Swipe encoder SHA-256", expected[:12], str(digest)[:12],
              matches=expected == actual == digest)


def packages():
    version = pin("tools/fetch-mozc.sh", r"^version=(\S+)")
    arm = fetch("https://archlinuxarm.org/packages/aarch64/fcitx5-mozc")
    # Arch may add an epoch or a fractional rebuild. Never accept just the
    # numeric prefix of an otherwise unrecognized version token.
    match = re.search(rb"fcitx5-mozc\s+((?:\d+:)?\d+(?:\.\d+)+-\d+(?:\.\d+)?)(?=[\s<]|$)", arm)
    yield row("Mozc server (Frame)", version, match[1].decode() if match else "")
    yield row("Mozc server (host)", version, arch_package("fcitx5-mozc"))
    for name in ("anthy", "ibus", "libibus", "ibus-table-chinese"):
        arch = "any" if name == "ibus-table-chinese" else "x86_64"
        manifest = "ibus" if name == "libibus" else name
        version = pin(f"scripts/simulator-appimage/{manifest}.sha256",
                      rf"^# {name}-(\S+)-{arch}\.pkg\.tar\.")
        yield row(f"{name} (simulator)", version, arch_package(name, arch))
    # This optional library is copied from the build host. Only the simulator
    # manifest tells us which version was actually bundled.
    manifest = ROOT / "out/simulator/FullKeyboardSimulator.AppDir/usr/share/licenses/BUNDLED.txt"
    yield hangul(manifest)


def hangul(manifest):
    name = "libhangul (built simulator)"
    text = manifest.read_text() if manifest.is_file() else ""
    match = re.search(r"^libhangul\.so[^:]*: libhangul (?:\d+:)?([\d.]+)-", text, re.MULTILINE)
    if not match:
        return f"{name:32} {'no local version':23} {'':23} SKIPPED"
    tag, _ = release(GITHUB + "libhangul/libhangul", r"libhangul-\d+\.\d+\.\d+")
    return row(name, match[1], tag.removeprefix("libhangul-"))


def asset_digests(project, tag):
    if not tag:
        return {}
    data = metadata(f"https://api.github.com/repos/AppImage/{project}/releases/tags/{tag}")
    if not isinstance(data, dict) or data.get("tag_name") != tag or not isinstance(data.get("assets"), list):
        return {}
    return {a["name"]: a.get("digest") for a in data["assets"]
            if isinstance(a, dict) and isinstance(a.get("name"), str)}


def appimages():
    for project, pattern, names in [
        ("type2-runtime", r"\d{8}", ["runtime-aarch64", "runtime-x86_64"]),
        ("appimagetool", r"\d+\.\d+\.\d+", ["appimagetool-x86_64.AppImage"]),
    ]:
        tag, _ = release(GITHUB + "AppImage/" + project, pattern)
        digests = asset_digests(project, tag)
        for name in names:
            if name == "runtime-aarch64":
                version = pin(THIRD_PARTY, r"AppImage/type2-runtime\), release\s+`(\d+)`")
                digest = pin(THIRD_PARTY, r"AppImage/type2-runtime\), release\s+`\d+` \(SHA-256 `" + DIGEST)
            else:
                version = pin("docs/simulator.md", rf"AppImage/{project}/releases/tag/([\d.]+)\)")
                digest = pin("docs/simulator.md", re.escape(name) + r"`, SHA-256 `" + DIGEST)
            same = digests.get(name) == "sha256:" + digest
            upstream = tag
            if version == tag and not same:
                upstream += " hash changed" if digests.get(name) else " no digest"
            yield row("AppImage " + name.split(".AppImage")[0], version, upstream)


def dictionaries():
    words = pin("tools/build_japanese_words.py", '^MOZC_COMMIT = "' + COMMIT)
    faces = pin("tools/build_japanese_kaomoji.py", '^MOZC_COMMIT = "' + COMMIT)
    upstream = head(GITHUB + "google/mozc")
    yield row("Mozc dictionary and kaomoji", words[:12], upstream[:12], matches=words == faces == upstream)
    ranks = "tools/build_chinese_ranks.py"
    mcb = pin(ranks, '^MCBOPOMOFO_COMMIT = "' + COMMIT)
    tag, commit = release(GITHUB + "openvanilla/fcitx5-mcbopomofo")
    yield row("McBopomofo (ranks)", mcb[:12], f"{tag} {commit[:12]}".strip(), matches=mcb == commit)
    for name, local, repo in [
        ("rime-cantonese (ranks)", pin(ranks, '^RIME_CANTONESE_COMMIT = "' + COMMIT),
         GITHUB + "rime/rime-cantonese"),
        ("Swipe word lists", pin(LEXICONS, r"aosp-dictionaries, commit\s+`" + COMMIT),
         "https://codeberg.org/Helium314/aosp-dictionaries"),
        ("FrequencyWords", pin(LEXICONS, r"FrequencyWords, commit\s+`" + COMMIT),
         GITHUB + "hermitdave/FrequencyWords"),
        ("jieba", pin(LEXICONS, r"fxsjy/jieba commit `" + COMMIT), GITHUB + "fxsjy/jieba"),
        ("LDNOOBW", pin(LEXICONS, r"Bad-Words,\s+commit `" + COMMIT),
         GITHUB + "LDNOOBW/List-of-Dirty-Naughty-Obscene-and-Otherwise-Bad-Words"),
    ]:
        latest = head(repo)
        yield row(name, local[:12], latest[:12], matches=local == latest)
    data = metadata("https://pypi.org/pypi/pypinyin/json")
    info = data.get("info") if isinstance(data, dict) else None
    version = info.get("version") if isinstance(info, dict) else None
    yield row("pypinyin", pin(LEXICONS, r"pypinyin ([\d.]+) "), version if isinstance(version, str) else "")
    emoji = fetch("https://unicode.org/Public/emoji/latest/emoji-test.txt")
    match = re.search(rb"^# Version: ([\d.]+)", emoji, re.MULTILINE)
    yield row("Unicode emoji", pin(THIRD_PARTY, r"emoji-test.txt` version ([\d.]+) "),
              match[1].decode() if match else "")


def chinese_packs(enabled):
    version = pin("cmake/chinese-models.cmake", r'model_tag STREQUAL "(v[\d.]+)"')
    if not enabled:
        return f"{'Chinese model packs':32} {version:23} {'use --models':23} SKIPPED"
    repo = pin("tools/chinese_release.py", r'^REPO = "([\w.-]+/[\w.-]+)"')
    tag = query("gh", "api", "--hostname", "github.com",
                f"repos/{repo}/releases/latest", "--jq", ".tag_name")
    return row("Chinese model packs", version, tag.decode(errors="replace").strip())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--models", action="store_true",
                        help="use gh to check the private Chinese model release tag (metadata only)")
    args = parser.parse_args()
    print(f"{'Component':32} {'Pinned':23} {'Upstream':23} State")
    # Keep the output order stable while independent upstreams respond.
    groups = (engines, protocols, models, packages, appimages, dictionaries)
    with ThreadPoolExecutor(max_workers=len(groups)) as pool:
        for rows in pool.map(lambda group: list(group()), groups):
            for line in rows:
                print(line)
    print(chinese_packs(args.models))
    print("\nCHECK means a difference or unavailable upstream data. See docs/upkeep.md.")


if __name__ == "__main__":
    main()
