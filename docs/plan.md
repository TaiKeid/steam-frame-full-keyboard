# Roadmap

Full Keyboard runs on Steam Frame and, experimentally, on Linux PCs with KDE Plasma on Wayland. The [Steam Frame installer](installer.md) offers native keyboard replacement, startup with SteamOS and support for flatscreen Steam Remote Play. The separate [PC app](pc-linux.md) handles SteamVR Desktop and can act as a companion during Remote Play.

## Implemented since 0.22.1

- [SteamVR Desktop on Linux](pc-linux.md#launch), with desktop and VR settings, per-app typing methods, local or self-hosted dictation and optional SteamVR startup.
- [Device sync](pc-linux.md#sync-with-steam-frame) with explicit pairing, a choice of initial settings and shared shortcut profiles. Each device owns its commands, scripts and app assignments.
- Keyboard handoff between Steam Frame and PC windows. The keyboard follows each dashboard and keeps its relative position when switching tabs or ending a stream.
- [Steam Frame Companion mode](pc-linux.md#flatscreen-steam-remote-play) for native PC typing in flatscreen Steam Remote Play. The app can stay in the system tray between streams.

## Implemented

The following milestones describe the releases in which each feature first appeared.

- Native ARM64 overlay, libei key delivery, desktop preview, and image export.
- Full-size US, international, and Japanese layouts with editable JSON profiles.
- European/Cyrillic XKB profiles, Brazilian ABNT2 geometry, integrated Japanese, Simplified/Traditional Pinyin and Korean two-set composition, plus external JIS mode.
- In-VR settings, theme selection, favorites, reload, and persistent configuration.
- Stable-release checks, from Settings and every few hours, and verified, staged update/restart with rollback, checked in the headset on recent releases. See [updates](updates.md).
- Laser-trigger movement from a line below the keyboard, optional grip movement, same-hand stick depth in either controller mode, laser corner resizers, and optional release-only horizon alignment, enabled by default.
- Dashboard position/rotation following and dashboard-only visibility/input by default.
- Saved placement, single-instance launches, and relaunch-to-recenter.
- Per-controller haptics, cancellation paths, host tests, and ARM64 release packaging.
- Swipe typing, powered by FUTO Swipe (0.9.0), with Polish, Dutch and Swedish added in 0.11.0. See [swipe typing](swipe-typing.md).
- Japanese 12-key flick input and typing over pinned windows in passthrough (0.9.0).
- Emoji picker with recent emoji, categories and skin tones, and resizing from the corners (0.10.0). See [emoji picker](emoji.md).
- Dictation on device or with a self-hosted Whisper server, in an editor or typed straight into the focused app (0.11.0). See [dictation](dictation.md).
- 25 more national layouts, each with dictation, for 37 languages in all; Korean 12-key input, removed in 0.15.0; emoji favorites (0.11.0).
- Ten more themes, a raised Settings design, and Settings cards that glide and drag (0.11.0).
- Shell integration protocol 1: alternative shells launch the keyboard in hosted mode and control it over an inherited connection (0.11.0). See [shell integration](integration.md).
- Focus mode, which keeps the keyboard up between text fields and flags typing into a window out of sight; nothing is typed while Steam's dashboard has focus; a see-through Background; and clicking floating windows from Stay open over apps (0.12.0). See [configuration](configuration.md).
- Additional languages in place of favorites, 35 more keyboards including Traditional Chinese Zhuyin, Cangjie and Quick, haptic sounds, swipe typing in the dictation editor, and automatic update checks (0.13.0).
- Text selection in the dictation editor with its own Copy, Cut and Paste keys, and a Cut key on the keyboard (0.14.0).
- Japanese conversion with Mozc, live candidates, learning and a four-row flick layout; Korean typed as on a PC, with 한/영; Pull for Shift; presses between keys; and a desktop simulator (0.15.0).
- Typing into PC apps through Moonlight and Sunshine: keys go as keys, other text a character at a time through Moonlight's Ctrl+Alt+Shift+V paste, and dictation types. See [streamed games](streamed-games.md) (0.16.0).
- The keyboard's interface in 14 languages, following Steam's language, with typing suggestions, Colemak-DH, High Contrast and terminal-safe Cut, Copy and Paste (0.16.0). See [localization design](localization-design.md).
- Chinese with libime for Pinyin and McBopomofo for Zhuyin, learning and typing as PC input methods do; swipe typing and suggestions in 25 more languages; the interface in Czech, Latin American Spanish and European Portuguese; Key vibration; and an installer that sets the keyboard up without a terminal (0.17.0). See [installer](installer.md).
- Streaming support: typing into games and applications that Steam streams from a PC, every key and shortcut, and text in any language from a Windows PC; a more finished look for the keys with Hover fade, a calmer swipe trail and toolbar tooltips; and an installer that says whether it updates, downgrades or reinstalls (0.18.0). See [streamed games](streamed-games.md).
- A Curved keyboard bent at its side handles; Ctrl, Alt and Super held down while their key is held, and every sticky modifier locked by a long hold or a double tap; a theme picker with pictures of each theme, twelve more themes and swipe trails in each theme's colors (0.19.0).
- [Offline Chinese conversion](languages.md#chinese-engines) with two [bundled models](building.md#offline-chinese-models), on-demand candidate expansion, Pinyin segment correction and Traditional personalization (0.21.0).
- Quick English on Chinese keyboards and [physical key replay](simulator.md#replay-a-physical-key-sequence) in the desktop simulator (0.21.0).
- Optional [Remember last language](configuration.md#additional-languages) for the layout and language last chosen on the toolbar. The main keyboard remains the default (0.22.0).
- [Offline dictation](dictation.md#on-device-recognition) with one download for Cohere Transcribe 2.0 Nano and Whisper small. The active language and Chinese script select the model, including when the headset takes over from a speech server (0.22.0).
- [Longer dictation drafts](dictation.md#editor) with up to 4,000 typed characters and room for speech up to 5,000 characters. [Self-hosted dictation](dictation.md#entering-the-server-address) accepts a host, IP address or URL (0.22.0).
- [Update handoff](updates.md) fixes and [manual installation](installer.md#manual-installation) with the wizard defaults or `--no-defaults` (0.22.1).

## Before each release

- Independent code review and resolution of actionable findings.
- The [upkeep checklist](upkeep.md) for third-party code and SteamOS dependencies.
- Review the [release checklist](releasing.md) and [manual acceptance matrix](acceptance.md).
- Confirm install/update/uninstall instructions from a fresh release archive.
- Review the public repository and package for private files and complete third-party notices.

## Native replacement

- [x] Default-off setting, temporary bridge, request readiness and independent native fallback.
- [x] Resident panel dismissal with × and a separate Settings Quit shown only in replacement mode.
- [x] Optional Start with SteamOS, dependent on replacement, with hidden background startup.
- [x] Isolated request, timeout, target-switch, Unicode and cleanup regressions.
- [x] In-headset automatic Steam-field, dashboard summon and zero-flash acceptance.
- [x] Crash, hang, backend loss and sleep/wake acceptance with usable native recovery.
- [ ] Buffered requests and broader native target coverage.

## Shortcut bar

A bar of the user's own buttons above the keyboard: shortcuts, macros, and scripts or commands, in profiles chosen by hand or tied to an app. See the [design](shortcut-bar-design.md). Released in 0.20.0, except renaming in place; each box is ticked once its headset acceptance passes.

- [x] Frame probes: what Gamescope reports for streams, key spacing, and a program started by the keyboard.
- [x] The shortcuts file with its validation, and sending shortcuts into a private receiver.
- [x] The bar on the keyboard: drawing, laser areas, the toolbar button and sideways scrolling.
- [x] The picker menu with manual switching, and the Settings switch.
- [x] The editor: profiles, buttons, and labels and key recording on a mini keyboard inside it.
- [x] Apps: assigning a profile and switching to it when the app has the keys.
- [x] Macros: keys and waits, repeated a number of times or while held.
- [x] Run: a script from the scripts folder or a typed command.
- [ ] Renaming a button in place with the stick, after a Frame probe of the stick press.
- [x] Interface languages, READMEs, documentation and the acceptance list, then acceptance in the headset.

## Further work

- Keep **Typing methods** and **Use Ctrl+Shift+U for Unicode** specific to Linux. For Windows, test native Unicode and emoji entry in desktop apps and games before deciding whether any per-app controls are needed.
- Broader local-app, nested-desktop, and language testing.
- Fluent Japanese-user feedback on composition and candidate controls.
- Broader application testing for Unicode delivery and native shortcuts across system keymaps.
- Sleep/wake, runtime-update, and longer-session testing.
- Measured battery, memory, and latency results.
- Shell integration: `theme.derive`, the Wayland input method bridge, and headset checks of anchors, two-hand forwarding and the update handover.
- An in-app update while dictating, tested in the headset.

Swipe typing for native Japanese and Korean conversion was dropped. Their English modes use English swipes; see [swipe typing](swipe-typing.md#milestones). The PC app types into focused desktop windows. Steam Search and VR apps' own keyboard requests continue to use Steam. Full Keyboard does not synchronize clipboards. See [changelog](../CHANGELOG.md) for released behavior changes.
