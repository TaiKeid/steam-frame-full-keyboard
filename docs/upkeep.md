# Upkeep checklist

Full Keyboard builds on pinned third-party code and data, on libraries SteamOS provides, and on private Steam and SteamOS behavior that no version number pins. This checklist keeps all three current. Licenses and attribution for the pinned code are in [third_party/README.md](../third_party/README.md); release steps are in [releasing](releasing.md).

## When

- Monthly, and before every release.
- After a SteamOS, Steam client or SteamVR update on the Frame: see [SteamOS libraries](#steamos-libraries) and [private behavior](#private-behavior).
- When an upstream security fix is announced for anything below.

## Check for updates

```sh
tools/check-upstream.sh
```

The checker uses Python 3, Git and curl. It reads the pins from the files that own them and queries public upstreams over HTTPS. It compares numbered releases, package revisions, or branch heads for data pinned to a commit. It checks each AppImage runtime and appimagetool against the release asset digest, ignoring rolling `continuous` builds. For the three protocol XML files and the FUTO encoder it compares full SHA-256 hashes. The table abbreviates hashes for display. A newer protocol release can still show **current** when the file we ship is identical.

**CHECK** means the pin differs or the upstream result was unavailable. Retry unavailable checks before drawing conclusions. A branch can move without changing the specific data we use. The optional libhangul row reads the last simulator build's `BUNDLED.txt` and shows **SKIPPED** if there is no local version. Review the named Leipzig corpus snapshots by hand when changing languages or vocabulary. Check system libraries separately [on SteamOS](#steamos-libraries).

The checker compares the [public Chinese model release](https://github.com/TaiKeid/steam-frame-full-keyboard-models/releases/latest) with the development pin by default. It reads only release metadata. Packaging downloads and verifies both archives and their contents.

For each change under consideration:

1. Read upstream's changelog or the diff of the files we use, and decide: update, or stay and record why.
2. To update, change the pin where the table below says. Then update the license file and [third_party/README.md](../third_party/README.md) in the same commit.
3. Run that row's tests, then the [integration tests](#integration-tests).
4. Record the date, the versions and the decision in the release notes, or in the changelog when users notice it.

## Pinned third-party code and data

| Component | Pin lives in | Used for | After updating, run |
| --- | --- | --- | --- |
| whisper.cpp and GGML | `tools/build-whisper.sh` (`pinned=`), `third_party/whisper.cpp/LICENSE` | On-device dictation, `whisper-quantize` and Chinese phonetic inference | Build both targets. Test dictation and compare the [Frame benchmarks](dictation.md#on-device-recognition) for each format. Run the Chinese model checks below with the new GGML. |
| Whisper models | `MODEL_REVISION`, `MODELS` and `Q4_BYTES` in `dictation/dictation_helper.py`, file names and sizes in `src/config.cpp` | Downloads, offline readiness and repair | Run the helper download tests, verify each format on the Frame and compare the locally converted 4-bit file size. |
| Cohere Nano | `tools/build-cohere.sh` (speech.cpp and ggml), `third_party/speech.cpp/`, `NANO_REVISION`, `NANO` and `NANO_LANGUAGES` in the helper, file and size in `src/app.cpp` | Offline dictation | Build both targets and run the [dictation checks](acceptance.md#dictation). Compare [Frame measurements](dictation.md#frame-measurements) on the same recordings and check Chinese script selection before changing pins. |
| ExecuTorch with XNNPACK | `tools/build-executorch.sh` (`pinned=`), `CMakeLists.txt` (`expected_executorch`), `third_party/executorch/` | Swipe model runtime | Rebuild both prefixes. The simulator and Frame release presets check the installed version header when swipe is included. Run `dependency-prefixes`, `swipe-model` and a swipe in the headset. |
| FUTO Swipe encoder | `third_party/futo-swipe/README.md` (revision, SHA-256), `model_fp32.pte` | Swipe typing | `swipe-model`; the license notice beside the setting is still accurate |
| Mozc server (fcitx5-mozc) | `tools/fetch-mozc.sh` (`version=`, a SHA-256 per architecture), `third_party/mozc/` | Japanese conversion | Check both packages' signatures before pinning ([building](building.md#dependencies)); `tools/fetch-mozc.sh` for host and frame-arm64; `japanese-input`; the simulator's `--japanese-candidates` report over a fixed phrase set, compared with the pinned version's; Japanese conversion and the server's memory in the headset |
| Mozc common-word and kaomoji data | `tools/build_japanese_words.py` and `tools/build_japanese_kaomoji.py` (`MOZC_COMMIT`, currently `0066d6ddd63723c814b795ca0ff950b32224b8dc`); `japanese/README.md` records source hashes | Japanese completion and kaomoji | Keep both pins identical; rebuild both lists and update source hashes; `japanese-input`; compare the simulator's `--japanese-candidates` report over a fixed phrase set |
| Chinese phonetic models | `tools/chinese_release.py` fetches the latest release for packaging. `cmake/chinese-models.cmake` pins v1.1.0 for development | Simplified Pinyin, Traditional Pinyin and Zhuyin | Recheck ordered candidates, learning and typing on both architectures. Verify archive contents and licenses against both pack manifests. Run `chinese-release-runtime` to check rejection of a correctly hashed pack with unsupported settings. |
| Chinese character ranks | `tools/build_chinese_ranks.py` (`MCBOPOMOFO_COMMIT`, `RIME_CANTONESE_COMMIT` and the SHA-256 of the three source files), `chinese/README.md` (output hash), `third_party/chinese-ranks/` | Cangjie and Quick candidate order | Rebuild `chinese/char-ranks.txt` and update its hash; `table-composition`; the simulator's `--chinese-candidates --chinese-method chinese-quick` over common codes (我 的 這 嗎 了 嘅 first or second) |
| AppImage Anthy, IBus and Chinese tables | `scripts/simulator-appimage/{anthy,ibus,ibus-table-chinese}.sha256` (package versions, archive hashes and payload hashes) | Desktop simulator conversion, Japanese emoji candidates, Cangjie and Quick | Check the new packages and their licenses; regenerate payload hashes from the packages; update the adjacent third-party notices; build the AppImage and try each input method. Packaging rejects unpacked inputs whose bundled bytes differ from the pins |
| AppImage runtime (type2-runtime) and appimagetool | [Installer](installer.md#appimage), `third_party/README.md` and [simulator](simulator.md#appimage) | ARM64 installer and x86-64 simulator | Verify both runtime hashes and the tool hash. Build both images, run the simulator and open the installer in Dolphin on the Frame with FUSE 3. |
| Swipe word lists | `swipe/lexicons/README.md` (commit, source hashes), `tools/build_swipe_lexicon.py` | Swipe vocabulary | `swipe`, `swipe-chinese` |
| Offensive word lists (LDNOOBW) | `swipe/lexicons/README.md` (Offensive words: commit, hashes), `tools/build_offensive_words.py` (`ROOTS`, `KEEP`) | Typing suggestions hold these back until used | `word-suggestions`, `typing-suggestions`; rebuild the lists after any word list changes |
| libei client | `third_party/libei/provenance.json`, `third_party/libei/` | Typing into local apps | `ei-handshake`, `ei-recovery`; `ei-target-probe` in its own receiver; the [input matrix](acceptance.md#input-matrix). If SteamOS's own libei gains the negotiation fix, consider dropping the copy |
| OpenVR header | `third_party/openvr/openvr.h` | Overlay, input and render-model calls | Full build; every VR check in [acceptance](acceptance.md) |
| Overlay texture (frame-perf-overlay) | `third_party/overlay_texture/`, commit in `third_party/README.md` | Persistent Vulkan textures | `rendering`; the panel in the headset at every size |
| Gamescope input-method protocol | `third_party/gamescope/gamescope-input-method.xml`, commit in `third_party/README.md` | Unicode text into local apps | `unicode-target-probe`, `japanese-target-probe`; Unicode, Japanese and dictation Send in local apps |
| Data-control protocols | `third_party/wayland-protocols/ext-data-control-v1.xml` and `third_party/wlr-protocols/wlr-data-control-unstable-v1.xml`, tag, commits and SHA-256 in `third_party/README.md` | Setting the clipboard of a nested desktop such as SteamOS's: the standard protocol, the only one KWin 6.6 offers, else wlroots' older one | `clipboard`; in the Desktop, dictation's paste Send and KDE Desktop Unicode set to Paste |
| Unicode emoji list | `tools/emoji_table.py`, version and SHA-256 in `third_party/README.md` | Emoji picker | `emoji`. Only emoji the Frame's color emoji font draws are listed, so check that font's version before taking a newer Unicode version |

## SteamOS libraries

These are linked or used as the Frame provides them, never bundled:
- Anthy;
- libibus (`libibus-1.0.so.5`) and `/usr/share/ibus/dicts/emoji-ja.dict` (Japanese emoji candidates);
- libhangul;
- libsqlite3 and the `cangjie5` and `quick5` tables in `/usr/share/ibus-table/tables` (Cangjie and Quick);
- Cairo, Pango, HarfBuzz and GLib;
- json-c, xkbcommon, XCB and the Wayland client;
- zlib (`libz.so.1`), which unzips the resources built into the keyboard, the installer and the simulator;
- Vulkan, SDL2 and SteamVR's `libopenvr_api.so`;
- FUSE 3 (the installer's AppImage);
- bubblewrap (`bwrap`), Mozc's sandbox where it is installed;
- Python 3 (the dictation and update helpers), 3.14 on SteamOS 0.5.10;
- PipeWire and WirePlumber (`pw-record`, `pw-dump`, `pw-link`, and `libpipewire-0.3.so.0` for Haptic sounds);
- the system fonts.

After a SteamOS update:

- Refresh the [ARM64 sysroot](building.md#arm64-sysroot) from the Frame, rebuild, and run the ARM64 core tests on the Frame ([tests](building.md#tests)), with `FRAMEKEYBOARD_TEST_ANTHY_REQUIRED=1`.
- Build releases against the stable SteamOS libraries. A sysroot copied from a beta Frame can tie binaries to newer symbol versions that stable SteamOS can't load, such as glibc 2.43's `acosf` and `sqrtf` in the swipe and whisper engines. Keep such a copy apart until stable catches up, and check release binaries with `objdump -T` for symbol versions newer than stable's.
- Package again: `scripts/package.sh` checks that the release binaries, the streaming library and its gate included, are AArch64, stripped and free of build paths (`tools/check_release_binary.py`), that the streaming library depends only on Steam's OpenVR library, found in its own folder, and offers only the call it wraps (`tools/check_stream_library.py`), that the executable has no composition-library or system-libei startup dependency, and that the sysroot has every library version Mozc's prebuilt server needs (`tools/check_frame_libraries.py`).
- Check that every bundled script still renders in the headset, including Arabic, Hebrew, Devanagari, Thai, Greek, CJK and emoji. A missing font shows blank keys.

## Private behavior

Nothing pins these. Each one is feature-checked at runtime and fails safe, but an update can still turn a feature off. After a SteamOS, Steam or SteamVR update, check every row:

| Behavior | Used by | How to check |
| --- | --- | --- |
| Steam's local UI debugger on `127.0.0.1:8080` and its keyboard interfaces | [Native keyboard replacement](native-replacement.md) | The [validation list](native-replacement.md#validation). Settings names the reason when it is unavailable |
| Steam dashboard overlay keys, such as `valve.steam.gamepadui.main` | Placement next to the dashboard | Summon from the dashboard; placement and auto leveling |
| Frame controller render models (`frame_controller_left` and `_right`, the `trigger`, `bumper` and `tip` components) | Passthrough pointer, panel drag and resize, keys held off the panel | Passthrough typing, a laser drag and resize, and a repeating key held past the panel's edge |
| SteamOS microphone filters (WirePlumber smart filters in `/etc/pipewire/pipewire.conf.d/`) and the `pipewire-0-manager` socket | Dictation records the raw microphone | Dictate with and without a game; the log shows "recording the microphone without the game's voice filters" only with a game. See [microphone](dictation.md#microphone) |
| Gamescope's text and keymap behavior | Typing and Send's pace | If text arrives scrambled: send a 900-character text to a disposable receiver with `text-replace-probe`'s `whole` and `paced` commands, idle and under load, and count wrong characters (see [Send](dictation.md#send)) |
| Steam app IDs as window names for local games | Native replacement over local games | A local game's keyboard button with replacement on |
| Steam's streaming client: program name `streaming_client`, keyboard requests on `steamlink_openvr-overlay` with dispatch set, SDL's OpenVR driver loading `SDL_OPENVR_LIBRARY` and asking for `FnTable:IVROverlay_026` (82 functions, `PollNextOverlayEvent` in slot 48), SDL's `SDL_PushEvent`, `SDL_GetKeyboardFocus` and `SDL_GetWindowID` in its process (and `SDL_PeepEvents`, used when present to count text events SDL still holds), Steam's library at `~/.local/share/Steam/steamrtarm64/libopenvr_api.so`, and Steam's user service `steam.service` taking drop-ins | [Streaming support](streamed-games.md#through-steams-own-streaming-streaming-support) | Restart SteamOS with it on: Settings shows neither the restart line nor the failed check. In a stream from a PC, the keyboard button opens Full Keyboard and letters, a shortcut and, from a Windows PC, Cyrillic arrive; a key press does not click on the PC. Turned off, the stream goes back to Steam's keyboard |
| KWin scripting in SteamOS's Desktop (`org.kde.kwin.Scripting`, `workspace.windowActivated`, `resourceClass`) and `libsystemd.so.0` | Terminal Cut, Copy and Paste inside the Desktop ([design](terminal-edit-keys-design.md#steamoss-desktop)), and the shortcut bar's profiles for Desktop apps | Open the Desktop with Konsole and Dolphin: Cut shows disabled in Konsole and not in Dolphin, and Copy and Paste work in both; a profile assigned to Konsole shows when it is in front |
| Steam's app data: `appcache/appinfo.vdf` (version `0x07564429`), `steamapps/libraryfolders.vdf` and `appmanifest_*.acf`; `streaming_client`'s `--appid` | The shortcut bar's app names and which game is in front ([design](shortcut-bar-design.md#apps)) | Assign a profile to a local game and to a game streamed from a PC that isn't installed on the headset: its profile shows for each, and Used for names both |

## Integration tests

After any update above, run these in order and stop at the first failure:

1. `ctest --test-dir build/host --output-on-failure`, with `FRAMEKEYBOARD_TEST_ANTHY_REQUIRED=1` where Anthy is installed.
2. A cross-build with `FRAMEKEYBOARD_SYSROOT=… cmake --build --preset frame-arm64`, and the ARM64 core tests on the Frame.
3. The optional probes, each in its own disposable receiver ([tests](building.md#tests)): `ei-target-probe`, `unicode-target-probe`, `japanese-target-probe`, `shortcut-target-probe`, and `uinput-smoke-test` against its own device only.
4. In the headset:
   - the [acceptance](acceptance.md) checklist;
   - the native replacement [validation](native-replacement.md#validation);
   - dictation in editor mode and Type as I speak, on device and self-hosted, with and without a game.

## Last check

2026-12-26, for 0.22.1

- The upstream check matched the Chinese model release at v1.1.0, whisper.cpp 1.9.6, OpenVR 2.18.4 and both AppImage runtimes. The clean source tree had no built simulator for the optional libhangul check.
- Kept the tested dependency and data versions from 0.22.0. ExecuTorch 1.7.0, ibus-table-chinese 1.8.17-1, newer Mozc and rime-cantonese data and pypinyin 0.56.0 remain candidates for separate testing.

2026-12-23, for 0.22.0

- The upstream check matched whisper.cpp 1.9.6, OpenVR 2.18.4, the AppImage tools and the Chinese model release at v1.1.0. The simulator's optional libhangul version check needs a packaged image and was skipped in the clean source tree.
- Kept the tested ExecuTorch 1.6.0 and simulator ibus-table-chinese 1.8.15-1. Upstream offers 1.7.0 and 1.8.16-1 respectively. Check swipe inference and table ordering before adopting those changes.
- Mozc dictionary sources and rime-cantonese advanced, and pypinyin 0.56.0 is available. Kept the existing generated lists, character ranks and build inputs for this release. Regenerate and compare the resulting candidates together when updating those pins.

2026-12-17, for 0.21.0

- Updated ExecuTorch to 1.6.0 for swipe typing and the simulator's IBus library and Japanese emoji dictionary to 1.5.35-1. The Frame still uses its system IBus files.
- Updated to whisper.cpp 1.9.6 with GGML 1.0.0. Chinese conversion now passes the causal mask to softmax. On future upgrades, update the package versions in `CMakeLists.txt` together with the source pin and verify the linked archives on both targets.
- Updated the OpenVR header to 2.18.4. The Frame runtime exposed `IVROverlay_029` and `IVRInput_012` as well as the streaming client's separate `FnTable:IVROverlay_026`. The owner reported successful VR testing on SteamOS 0.5.12. Verify typing in an active stream after updating separately.
- Regenerated the Japanese word and kaomoji lists from Mozc. The word list replaced 574 of 20,000 reading and word pairs. Kept ヤバい as the first completion for やば through the chat preferences. The [subsequent Mozc changes](https://github.com/google/mozc/compare/0066d6ddd63723c814b795ca0ff950b32224b8dc...ab464869f973) left both input directories unchanged, so the data pin stays at `0066d6ddd637`. Updated the simulator's Cangjie and Quick tables to ibus-table-chinese 1.8.15-1.
- Updated to Emoji 18.0. The picker checks the installed font, so the nine new base emoji and ten tone variants stay hidden where unsupported. Noto Color Emoji 2.051 on the Frame still covers the previous 1,914 base entries.
- Updated the Vulkan texture code to frame-perf-overlay 0.4.0 and retained local upload and error handling. The wlroots XML added a deprecation notice. The standard data-control XML is identical in wayland-protocols 1.50.

2026-12-07, for 0.20.1:

- The upstream check found newer releases of whisper.cpp (v1.9.6), ExecuTorch (v1.6.0), OpenVR (v2.18.4), zstd (v1.6.0), extra-cmake-modules (v6.32.0), Fcitx (5.1.25) and libime (1.1.18). The overlay and Mozc dictionary repositories also advanced. This keyboard patch keeps the tested pins from 0.20.0.
- The Gamescope input-method protocol file, libei client, Whisper models, FUTO encoder, swipe word lists, Mozc server, McBopomofo, OpenCC, Cantonese ranks and Boost matched the pins. The emoji list stays at Unicode 17.0 for the font coverage described below.

2026-11-20, for 0.20.0:
- **Current:** whisper.cpp v1.9.5, libei 1.6.0, OpenVR 2.15.6, the Gamescope protocol file, the Whisper models, the FUTO Swipe encoder file, the Mozc server 3.35.6354.2-1, the word lists, and every Chinese engine pin but extra-cmake-modules: zstd 1.5.7, fcitx5 5.1.23, libime 1.1.17, McBopomofo 3.1.1, OpenCC 1.4.2, the rime-cantonese ranks and Boost 1.92.0.
- **ExecuTorch v1.6.0:** as for 0.19.0; the pin stays on v1.5.1.
- **frame-perf-overlay:** upstream's head is still the one compared for 0.19.0; nothing to take.
- **Mozc dictionary and kaomoji data:** upstream moved on, but none of the files the lists are built from changed (`dictionary0*.txt`, `suggestion_filter.txt`, the emoticon files); the pin stays.
- **extra-cmake-modules v6.32.0:** used only while configuring the Chinese engines; the pin stays.
- **Unicode emoji 18.0:** SteamOS still has Noto Color Emoji 2.051 (Unicode 17); the list stays at 17.0.
- **SteamOS libraries:** checked on SteamOS 0.5.10 (beta): every library and file listed above is there. Its Python is 3.14, and none of our helpers imports a module that later Python versions removed. Releases still build against stable's libraries.
- **Private behavior after that update:** exercised with development builds and the release candidates of this release: native replacement by the keyboard button, in Steam fields and for a stream's requests, on the older Steam interface and on the notification path through the developer switch; placement beside the dashboard; passthrough typing with a laser drag, resize and bend; typing into a stream from a Windows PC through Steam's streaming client, held keys and macros included; a streamed game shown by its name; dictation with and without a game (the microphone filters); a local game's keyboard button with replacement on; Cut, Copy and Paste in the Desktop's Konsole and Dolphin. Steam's app cache still has the version the reader expects (`0x07564429`), and Steam's SDL still asks for `FnTable:IVROverlay_026`.
- **Not repeated since that update:** the newer Steam interface where Steam has it.

2026-11-15, for 0.19.1: the same as for 0.19.0 below. SteamOS (0.5.9, beta) and Steam (client of 2026-11-13) had not changed since, so the private-behavior checks were not due.

2026-11-14, for 0.19.0:
- **Current:** whisper.cpp v1.9.5, libei 1.6.0, OpenVR 2.15.6, the Gamescope protocol file, the data-control protocols (wayland-protocols 1.50 has the same file; wlroots only marked theirs deprecated), the Whisper models, the FUTO Swipe encoder file, the Mozc server 3.35.6354.2-1, the word lists, the AppImage runtime 20251108 and every Chinese engine pin.
- **ExecuTorch v1.6.0:** nothing in it reaches the swipe engine (its thread-pool change doesn't apply with one thread; its XNNPACK fix is for quantized ops, the encoder is fp32); the pin stays on v1.5.1 until the next swipe work.
- **frame-perf-overlay:** its two texture files only gained a BGRA switch, which ours already has as a format parameter, and start-up cleanups; nothing to take.
- **Mozc dictionary and kaomoji data:** none of the files the lists are built from changed; the pin stays.
- **extra-cmake-modules v6.32.0:** used only while configuring the Chinese engines; the pin stays.
- **Unicode emoji 18.0:** the Frame still has Noto Color Emoji 2.051 (Unicode 17); the list stays at 17.0.
- **SteamOS libraries:** checked on SteamOS 0.5.9 (beta), newer than at 0.18.1; releases still build against stable's libraries. Native replacement started on every development deploy since; the stream and Desktop private-behavior checks were not repeated.

2026-11-13, for 0.18.1: the same as for 0.18.0 below. SteamOS and Steam had not changed since 0.18.0, so the private-behavior checks were not due.

2026-11-12, for 0.18.0:
- **Current:** whisper.cpp v1.9.5, libei 1.6.0, OpenVR 2.15.6, the Gamescope protocol file, the Whisper models, the FUTO Swipe encoder file, the Mozc server 3.35.6354.2-1, the word lists and every Chinese engine pin.
- **ExecuTorch, frame-perf-overlay, Mozc dictionary and kaomoji data, Unicode emoji:** as for 0.17.0 below; the pins stay.
- **AppImage runtime:** release 20251108.

2026-11-10, for 0.17.0:
- **Current:** whisper.cpp v1.9.5, libei 1.6.0, OpenVR 2.15.6, the Gamescope protocol file, the Whisper models, the FUTO Swipe encoder file, the Mozc server 3.35.6354.2-1, the word lists, and every Chinese engine pin: zstd v1.5.7, ECM v6.31.0, fcitx5 5.1.23, libime 1.1.17, McBopomofo 3.1.1, OpenCC 1.4.2, the rime-cantonese ranks and Boost 1.92.0.
- **ExecuTorch:** v1.6.0 is out; the pin stays on the v1.5.1-era build for this release and moves after it, with the swipe checks above.
- **frame-perf-overlay, Mozc dictionary and kaomoji data, Unicode emoji:** as for 0.15.0 below; the pins stay.
- **AppImage runtime:** release 20251108, needing only FUSE 3, which SteamOS has.

2026-11-06, for 0.15.0:
- **Current:** whisper.cpp v1.9.5, ExecuTorch v1.5.1, libei 1.6.0, OpenVR 2.15.6, the Gamescope protocol file, the Whisper models, the FUTO Swipe encoder file, the Mozc server 3.35.6354.2-1 and the word lists.
- **frame-perf-overlay:** no new upstream commits since the 0.14.1 comparison; the pinned texture code stays.
- **Mozc dictionary and kaomoji data:** upstream moved past the pinned commit; the pin stays until the next Japanese tuning round.
- **Unicode emoji:** SteamOS beta's Noto Color Emoji 2.051 draws all of Unicode 17.0, so the list moved from 15.1 to 17.0; 18.0 has emoji it doesn't draw. Stable SteamOS's older font hides the newer emoji at runtime.
- **SteamOS libraries:** the beta has glibc 2.43 and GCC 15.2.1; releases still build against stable's glibc 2.39 libraries.

2026-10-26:
- **Current:** whisper.cpp v1.9.5, ExecuTorch v1.5.1, libei 1.6.0, OpenVR 2.15.6, the Gamescope protocol file, the Whisper models, the FUTO Swipe encoder file and the word lists.
- **frame-perf-overlay:** moved 25 commits. `vk_texture.cpp` and `vk_texture.h` were moved to `src/`, with 23 and 4 changed lines; still to be reviewed against our local changes.
- **Unicode emoji:** 18.0 is out; we use 15.1. The Frame has Noto Color Emoji 2.042, which covers Unicode 15.0 emoji, so the list stays at 15.1 until the font is newer.
