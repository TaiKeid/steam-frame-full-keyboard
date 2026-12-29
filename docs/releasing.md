# Release checklist

The public name is **Full Keyboard for Steam Frame**; the launcher label is **Full Keyboard**. Keep executable names, config paths, overlay identifiers, and package names as `framekeyboard` for compatibility.

## Prepare

- Resolve actionable review findings. Compare the tree with the previous release tag and summarize what users gain, what changed for existing installations and any action they need to take. Group related work under **Unreleased** in the [changelog](../CHANGELOG.md). Fold changes to unreleased features into their introduction. Keep review IDs, test runs, implementation details and intermediate fixes in the development history.
- If the release includes the [Linux PC app](pc-linux.md), run the [paired-device checks](acceptance.md#linux-pc-and-paired-devices) with matching builds. Identify the supported desktop session and distinguish the PC download from the Steam Frame installer and simulator.
- Check all eight READMEs for features marked as unreleased or limited to development builds. Remove those labels for features included in the release and keep any upgrade instructions that still apply.
- Run the [upkeep checklist](upkeep.md): `tools/check-upstream.sh`, and the private-behavior checks after any SteamOS or Steam update since the last release.
- The project owner sets the version in `CMakeLists.txt` and updates README archive examples in every README. Contributors must leave release versions unchanged; see [version ownership](../CONTRIBUTING.md#version-ownership).
- Check the latest [public model release](https://github.com/TaiKeid/steam-frame-full-keyboard-models/releases). Record the selected tag and both archive hashes from the [official build](building.md#offline-chinese-models) with the release notes. The model release and keyboard release have separate versions.
- In the staged keyboard and simulator, check each pack's `model.json` hashes, license and notices. Test all three phonetic methods without network access. Keep the source archives, previous packs and training files out of the keyboard package.
- Run host tests and build the ARM64 package from a matching Frame sysroot.
- Run the safe ARM64 core tests on Frame and record the manual checks in [acceptance](acceptance.md). Do not turn untested items into claims.
- Check [dictation](acceptance.md#dictation) on a fresh installation and an upgrade with Whisper already installed. Verify that the package contains both CPU runners, their licenses and the quantizer, and that a manual model download requires confirmation. Also check the [one-time Steam Frame to PC setup choice](pc-linux.md#sync-with-steam-frame) that downloads missing models.
- Regenerate the [README image](building.md#refresh-the-readme-image) if the default appearance changed.
- Validate a clean install, update, rollback, and uninstall; preserve user settings.
- Run the release's installer on the Frame from a download: a first install after uninstalling, through its wizard, and an update over the previous release. Before uploading, try the package with the [test installer](installer.md#testing-unpublished-releases) on the Frame.
- With Streaming support on, check on the Frame that a stream still types after an in-app update and after the installer's Update, and that the installer's Downgrade below 0.18.0 and Uninstall remove its drop-in.
- Verify same-version reinstall and downgrade into fresh release directories, refusal while the instance lock is held, deletion only after activation/startup confirmation, and preservation of development/unmarked releases. Manual rollback reinstalls an older package; no permanent `previous` link is maintained. Keep a newer `install.sh` available to install packages whose bundled `install.sh` predates reinstall support.
- Check upgrade compatibility with the previous release's launcher arguments and environment. In-app updates preserve `~/.local/bin/framekeyboard` and do not run the new `install.sh`. Check that the original generated desktop entry picks up the new icon and customized entries remain unchanged. If a release needs new launcher flags or environment variables, keep older launchers working or provide a migration before offering that release through the updater. A manual install refreshes the generated launcher and desktop entry.
- Verify the new package with the previous release's updater helper, which performs the installation before the new helper can run. Preserve the `framekeyboard-VERSION-aarch64.tar.gz` and `SHA256SUMS` asset names, the `framekeyboard-VERSION-aarch64` archive directory, executable `bin/framekeyboard` and `bin/framekeyboard-native-guard`, and at least one JSON profile in each of `layouts`, `languages` and `themes` under `share/framekeyboard`. Keep `--version` printing `framekeyboard X.Y.Z`, `--check --data-dir PATH --config-dir PATH`, and startup confirmation through `FRAMEKEYBOARD_UPDATE_READY_FD` with a single byte `1` within 45 seconds. Format or protocol changes require an upgrade path the old helper already understands.
- Preserve the `--autostart` flag and both startup preference booleans for installations using Start with SteamOS. Verify a hidden boot start, native summon, manual summon, opt-out and update handoff without killing independent helpers.
- Check that LICENSE, third-party notices, every README and CHANGELOG are in the archive, and that their links into `docs/`, which the archive leaves out, point to the release's tag on GitHub.
- Prepare the [third-party source bundle](#third-party-source-bundle) for the installer, even for a Frame-only release.
- Inspect tracked files and Git history for private data before making the repository public. Do not publish local sysroots, user profiles, logs, backups, or credentials.

## Third-party source bundle

Starting with the first public release after 0.22.1, include a separate source download alongside the installer. Users can install the keyboard without downloading the sources. GitHub's generated source archives cover the tagged repository. Dependencies added during packaging need a separate check.

1. Identify the exact AppImage runtime used by the [installer build](installer.md#appimage). Record its architecture, upstream revision and SHA-256. Include the matching runtime source, the libfuse source and patches used for that build, other required build inputs, license texts, and instructions and scripts for rebuilding and relinking the runtime.
2. Check that the bundle can be used to rebuild the runtime with a compatible modified libfuse. Reuse a verified bundle only when the runtime and its build inputs still match. Record the bundle's filename and SHA-256 in the release notes.
3. For a public PC build, inventory the actual staged files, including the libraries in `third_party/system/BUNDLED.txt`, Anthy and its dictionary, libibus and the Chinese input tables. Include matching sources, packaging patches and build instructions where required. Check the notices against what shipped and verify that replaceable libraries can be substituted. This applies to both unpacked and AppImage downloads.

## Package and publish

```sh
export FRAMEKEYBOARD_SYSROOT=/absolute/path/to/frame-sysroot
export FRAMEKEYBOARD_EXECUTORCH_FRAME=/absolute/path/to/executorch-arm64
export FRAMEKEYBOARD_WHISPER_HOST=/absolute/path/to/whisper-host
export FRAMEKEYBOARD_WHISPER_FRAME=/absolute/path/to/whisper-arm64
export FRAMEKEYBOARD_COHERE_FRAME=/absolute/path/to/cohere-arm64
export FRAMEKEYBOARD_MOZC_FRAME=/absolute/path/to/mozc-arm64/mozc_server
export FRAMEKEYBOARD_APPIMAGETOOL=/absolute/path/to/appimagetool
export FRAMEKEYBOARD_APPIMAGE_RUNTIME=/absolute/path/to/runtime-aarch64
./scripts/package.sh
```

Packaging fetches the latest published model pair even when local development packs are present. The host decoder must load the selected pair and produce candidates in all three phonetic modes before the ARM64 build starts. Packaging repeats the conversions on the installed copies and checks every file under `lib/framekeyboard/chinese/<pack>/` before creating the archive. Each GGUF shares its directory with `LICENSE`, `NOTICES.md`, `MASSIVE-NOTICE.md` and the reading table license. The original `notices/` tree is preserved.

The script configures the ARM64 release preset, `frame-arm64-release`, from these variables. An unset ExecuTorch path leaves swipe typing out of the package. The script rejects [debug mode](building.md#debug-mode) and requires `framekeyboard-cohere`, `framekeyboard-whisper`, `whisper-quantize` and Mozc's server. It checks Mozc's library versions against the sysroot. See [build dependencies](building.md#dependencies) for the separate speech library prefixes.

Upload the generated `out/framekeyboard-VERSION-aarch64.tar.gz`, `out/SHA256SUMS` and `out/Full_Keyboard_installer-aarch64.AppImage` as assets for the matching tag. Every release carries the [installer](installer.md), built last by the same script from the same tree. Keep its name without a version: the README's **Quick install** button links to it through `releases/latest/download/`, which serves the asset of that exact name from the newest release. Use the archive basename from `SHA256SUMS`; do not rename it after hashing. The checksum file covers only that release's install archive: not the installer, so the README's `sha256sum -c SHA256SUMS` passes without it, and not GitHub's generated source archives. Give the installer's SHA-256, which the script prints, in the release notes; GitHub also shows it beside the asset.

Attach the verified third-party source bundle to the same GitHub release and link it from the release notes. Keep the existing installer name and the install archive's `SHA256SUMS` unchanged. Verify the source download and its digest after publication.

GitHub publication, repository naming, tags, and release visibility are separate deliberate steps. Preparing a local package does not publish it. No automatic upload workflow is configured.

Describe supported on-device use and known limitations in release notes. Link the README for installation and recovery. If the project has not yet completed a check, state that directly.
