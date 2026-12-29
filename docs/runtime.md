# Runtime and troubleshooting

For the experimental Linux PC app, see [SteamVR and Remote Play troubleshooting](pc-linux.md#checks). The steps below apply to Steam Frame. If the SteamVR Desktop window is transparent, check desktop capture before troubleshooting key delivery.

## Launch and dashboard behavior

The installed **Full Keyboard** launcher uses:

```sh
framekeyboard --vr --input ei --start-enabled
```

It connects to the running Frame Gamescope compositor at `/run/user/<uid>/gamescope-0-ei`. The headset's VR session must already be running. The app does not start SteamVR. A fresh manual install uses the [installer](installer.md) defaults, including native replacement and Start with SteamOS, unless you pass `--no-defaults`. The keyboard is visible and accepts input only while the dashboard is open, unless **Stay open over apps** keeps it up with the dashboard closed; with Replace native keyboard on, a keyboard request from a game or a stream outside the dashboard turns that on by itself. Hiding cancels keys, unfinished composition, and grabs.

First launch starts at 95 cm wide, tilted back 50° from upright, just beneath the dashboard. If the dashboard anchor is unavailable, it falls back to 65 cm below eye level and 85 cm forward. Placement follows dashboard position and full rotation, including when a local app tab is selected.

Quitting saves the pose, size, and dashboard reference. Reopening restores them. Launching an already running instance recenters it and preserves size; it also returns from Settings to the keys. A launch while the dashboard is hidden queues recentering for its next opening. Later launch flags do not change the running instance's backend or language. Quit it before changing those options.

When Integration → Replace native keyboard is enabled, × dismisses the current typing session and hides the panel while the app stays resident. The next supported native keyboard request reopens our panel. **Quit Full Keyboard** is available only in Settings while replacement is enabled; use it for a full exit before updates, removal or changing launch options. With replacement disabled, × exits normally. See [native replacement](native-replacement.md).

A temporary compositor pause releases held keys and resumes typing when its keyboard device returns. After a disconnect, native and Unicode connections retry in the background with a 1-second delay doubling up to 30 seconds. Old holds and text are never replayed. The "Keyboard paused or disconnected" status remains visible even if the interruption happened while the dashboard was closed. OpenVR session loss can still require a relaunch.

Tracking loss hides the keyboard and releases input. When tracking returns, the panel returns to its pose. A tracking-origin reset or a known saved tracking-space mismatch recenters it while retaining size. Corrupt saved placement is ignored. Forced termination cannot save the latest movement.

Keys have no fixed hold deadline: holding Shift with one hand or repeating Backspace can continue beyond ten seconds. A known controller losing tracking or leaving the panel cancels only its pointer; hiding, application-focus loss, and shutdown release all keys.

## Movement and feedback

By default, point at the line below the keyboard, hold the trigger, move your hand, then release to place it. The line matches the native dashboard handle: dark gray at rest, white and 10% wider while hovered or held, with an 80 ms transition. To use the original grip movement, enable Grab to move in the General settings card and Apply. In that mode the line is hidden; point at the keyboard and squeeze grab/grip to move and rotate it. While holding the movement line or grabbing, that hand's thumbstick moves it farther with up and closer with down. Line movement does not require holding grip. Grip must be released once after launch or a controller reconnect. Either controller can start movement, and only that pointer owns it until release. The AUX head cursor can also capture the line: aim with your head, hold AUX, move your head and release. Head tracking supplies its pose; haptics remain controller-only. Pinning disables both methods and hides the line. Tracking loss, hiding, recentering, or a 30-second movement timeout restores the typing state.

The keyboard reads grip travel from the native Frame controller model. Other controller models are unsupported. Steam updates that change this model may require an app update. No global SteamVR input setting is changed.

General → Auto leveling is on by default. Horizon assistance runs only after release: the long edge's tilt (one end higher) and turn away, within 5° in total, ease out over 500 ms, while the desk tilt around the long edge is kept. Disable Auto leveling and Apply to keep the edge as you placed it. Changing the setting preserves the current displayed pose. Corner resizers change the width within 45 cm to 2 m.

Press feedback uses 25 ms at full strength; release uses 8 ms at 35%, both at 150 Hz. Hover uses 4 ms at 10% and 240 Hz. Feedback goes to the controller responsible for the interaction. Toolbar actions, repeats, and dragging do not pulse. Optional [Haptic sounds](configuration.md) add a pop on the same key presses and releases.

## Language and input routing

Choose a language in Settings and Apply and save. The normal `--input ei` path
sends locally resolved Unicode characters, so system layouts and launch-time
language declarations do not control typing. Native Enter, arrows and shortcuts
remain available. See [language selection](languages.md).

Only the developer uinput backend and external Japanese JIS mode require a
matching target declaration. For an existing Japanese system keymap and IME,
select the JIS preset and launch with `--target-language ja-jis`. The optional
`FRAMEKEYBOARD_TARGET_LANGUAGE` launcher variable exists for that physical mode.

Unicode text follows the matching Wayland socket: for example, `/run/user/1000/gamescope-2-ei` pairs with `/run/user/1000/gamescope-2`. Relative names resolve under `$XDG_RUNTIME_DIR` in both backends. For nonstandard names, add `--text-socket PATH` explicitly; otherwise Unicode text is unavailable rather than being sent to the default compositor. `--text-socket` requires `--input ei`. Close the running keyboard before changing launch options, since launching a second instance only recenters the first.

For example, to address a different running compositor:

```sh
~/.local/bin/framekeyboard --vr --input ei --start-enabled \
  --ei-socket gamescope-2-ei
```

The optional `--input uinput` developer backend requires access to `/dev/uinput`; newly created devices were not discovered by the tested outer VR session. The installed launcher uses libei and does not need this backend.

Cut, Copy and Paste send Ctrl+X, Ctrl+C and Ctrl+V. In a terminal opened from the dashboard they use the terminal's own keys instead: Ctrl+Shift+C and Ctrl+Shift+V in Konsole, GNOME Terminal, Ptyxis, GNOME Console, kitty, foot, Alacritty, WezTerm, LXTerminal, Ghostty and st, and Ctrl+Alt+C and Ctrl+Alt+V in rxvt-unicode. A terminal has no cut, so Cut shows disabled there. xterm copies by selecting and pastes with the middle button, so all three keys show disabled there, and dictation's paste Send types instead. The keyboard knows the terminal by its program's name; inside SteamOS's Desktop, where it can't see the apps itself, the Desktop's own window manager tells it which app is active while the keyboard runs, so Konsole and the other terminals there get their own keys too ([design](terminal-edit-keys-design.md)). Konsole passes Copy to the program while nothing is selected, as it does for a real keyboard, so select first. The keys do not synchronize clipboards between sessions or read clipboard data. In Unicode mode Caps/Num Lock are local to this panel and do not change the system locks. Native modifier shortcuts remain subject to receiving-app behavior.

## Troubleshooting

| Symptom | What to check |
| --- | --- |
| Keyboard is missing | Open the dashboard, wake the headset, then launch Full Keyboard again to recenter |
| Keyboard is offscreen | Relaunch while it is running, or use the recenter icon |
| The mic key is missing | Check **Settings → Dictation**. For **On device**, press **Download** beside **Model**. For **Self-hosted**, check the server address. Japanese JIS and fields marked as passwords or PINs disable dictation. |
| Dictation works but Settings still offers a download | If Whisper is already installed, you can continue using it. **Download** adds Nano for [supported languages](dictation.md#languages) or replaces incomplete files. The confirmation shows the remaining download size. |
| The mic shows a headset after a server failure | With **Fall back to on device** enabled, wait 30 seconds or use **Test** after the server recovers. Speech captured during fallback stays on the headset. |
| App exits immediately | Run `~/.local/bin/framekeyboard` in a terminal and read the error; check that the VR session is running |
| Keys do not reach a local app | Focus a harmless text field first; check the Unicode text connection and chosen profile |
| Keyboard paused or disconnected | Wait for the compositor; native and Unicode connections retry in the background and old holds are cleared |
| Input connection was lost | Wait for background reconnect; old holds and text are discarded. For an unrecoverable resident failure, use Settings → Quit Full Keyboard, then relaunch |
| Wrong characters | Check the selected app language and custom XKB profile; physical uinput/external-JIS modes additionally need a matching target keymap |
| Copy/Paste fail in a terminal | Terminals opened from the dashboard get their own keys only if they are on the known list, by program name; Python-based terminals and terminals inside other apps are not detected. In SteamOS's Desktop, the same terminals are detected while the keyboard runs; if they aren't, as after a KDE update, tap Ctrl and Shift, then C or V. In xterm, select to copy and middle-click to paste |
| Grip does nothing | Release it fully, point at the keyboard, then squeeze; wake the controller and verify it is a Frame controller |
| Japanese only previews text | Check Anthy, fonts, the native text protocol, and the selected mode; see [Japanese input](japanese.md) |
| After a SteamOS update, a stream from the PC no longer starts, or shows a black window, with Streaming support on | Turn Streaming support off in Settings → Integration and start the stream again; it needs no restart. Report it, and turn it back on after the next Full Keyboard update. See [streamed games](streamed-games.md#what-keeps-it-from-breaking-streaming) |
| Streaming support is on but Steam's keyboard still opens in a stream | It starts after SteamOS restarts once; Settings says so under the switch. Start a new stream afterwards. If Settings says instead that the streaming library did not pass its check, the check at Steam's start refused it with this Steam version, and a restart alone won't change that: streams stay as Steam makes them. Turn Streaming support off and wait for a Full Keyboard update. If it says Streaming support is not available in this installation, a piece it needs is gone, such as Steam's own OpenVR library after a Steam update moved it; it can then be turned off but not on: turn it off and wait for a Full Keyboard update |
| `install.sh` says Full Keyboard is running | Quit Full Keyboard in Settings, then run it again. The [installer](installer.md) closes a running keyboard itself |
| New name is absent in Steam Library | A manually added shortcut has its own title; rename it to Full Keyboard in its Properties |

No input is sent with the dashboard closed unless Stay open over apps keeps the keyboard up, which a request outside the dashboard turns on by itself with Replace native keyboard on. For flat games and apps over Steam Remote Play, enable [Streaming support](streamed-games.md). For SteamVR Desktop, use the [PC keyboard](pc-linux.md#launch) to type into the focused PC app. A VR app's own keyboard requests stay with Steam. Focus behavior in nested desktops and floating apps needs testing per application. Do not assume success in a dedicated receiver proves every app works.

## Update, rollback, and removal

Use the centered Settings → Check for updates button for a verified download, installation and restart. See [updates](updates.md) for button states, requirements and recovery.

For a manual installation, quit Full Keyboard first. `install.sh` refuses if the app is running and holds the instance lock through activation. A fresh install releases that lock before starting and showing the keyboard. Use `bash install.sh --no-defaults` to skip setup and launch. It validates the copied ARM64 binary and profiles in a fresh staging directory before switching `current`, then removes the replaced production release. Settings under `~/.config/framekeyboard` are preserved. The same version can be reinstalled, and older versions can replace newer ones. A failed preparation leaves the current release usable; interrupted cleanup never deletes the release named by `current`.

To roll back, download an older release archive and its checksums, verify it and extract it as described in the README. Before rolling back to a release without Start with SteamOS, disable that option and apply it first. Before rolling back to a release older than 0.18.0, turn Streaming support off and apply it first: older releases neither use nor remove its drop-in for Steam's service. The installer's Downgrade does this itself. Quit Full Keyboard, then reinstall the older package. For an older package whose `install.sh` predates reinstall support, use `install.sh` from a newer extracted package and pass the older package directory:

```sh
bash /path/to/newer-package/install.sh /path/to/extracted-older-package
~/.local/bin/framekeyboard
```

Production installs keep no permanent rollback release or `previous` link. During an in-app update, the old release and preference snapshot survive until the new process confirms startup; a failed start restores the old release automatically. Cleanup only removes directories positively marked by the production installer/updater. Development deployments, historical unmarked releases and unrelated `previous` links stay untouched. Older installers/updaters keep their original retention behavior. The installed app label stays Full Keyboard when reinstalling an older binary.

To uninstall, use **Uninstall** in the [installer](installer.md), or run the uninstaller from the installed release or from an extracted package:

```sh
bash ~/.local/share/framekeyboard/current/uninstall.sh
```

It lists what it will remove and asks first; `--yes` skips the question. It stops the Start with SteamOS service and any running Full Keyboard. A normal stop gives keyboard requests back to Steam's keyboard and removes the bridge's hooks from Steam's UI. It waits on the instance lock until nothing runs, and waits for any install or update in progress. It then turns Streaming support off for a Steam that already loads its library, whose link then leads to Steam's own library, and removes its drop-in for Steam's service, the startup unit and its links, every installed release, the launcher, the menu entry, the runtime lock directory, the theme picker's pictures in `~/.cache/framekeyboard/theme-previews` (under `$XDG_CACHE_HOME` when it is set), which the app draws again whenever they are missing, and the shortcut bar's `app-names.json` beside them, with or without `--purge`; the cache folder goes too unless something else is left in it. It only removes files it recognizes as Full Keyboard's: a launcher, menu entry, unit or drop-in of the same name written by another program stays. Settings, keyboard placement, custom profiles, the shortcut bar's `shortcuts.json` and your Run scripts in `~/.config/framekeyboard/scripts/` stay unless you add `--purge`, which deletes that whole folder, `~/.config/framekeyboard`. Running it again when nothing is installed is harmless. Releases before the uninstaller was added do not contain it; use the one from a newer extracted package.

To remove it by hand instead, turn Streaming support off in Settings → Integration if it is on, quit Full Keyboard (Settings → Quit Full Keyboard with native replacement enabled), then run:

```sh
systemctl --user disable --now framekeyboard-autostart.service
rm -f ~/.config/systemd/user/framekeyboard-autostart.service \
      ~/.config/systemd/user/steamvr.service.wants/framekeyboard-autostart.service \
      ~/.config/systemd/user/gamescope-session.target.wants/framekeyboard-autostart.service \
      ~/.config/systemd/user/steam.service.d/50-framekeyboard-stream.conf
systemctl --user daemon-reload
rm ~/.local/bin/framekeyboard
rm ~/.local/share/applications/framekeyboard.desktop
rm -r ~/.local/share/framekeyboard ~/.cache/framekeyboard
```

If you added a Steam Library shortcut manually, remove it through Steam too. No OS, Steam or stock keyboard files need restoring.

## Developer diagnostics

Desktop preview and PNG export never inject input. A direct `--vr` binary launch also starts input-disabled unless a backend and `--start-enabled` are supplied. Normal compositor input does not require `--target-language`; physical uinput and external Japanese JIS mode still require a matching target declaration. For an input-disabled installed VR check, close any running instance first, then use:

```sh
~/.local/bin/framekeyboard --vr --input none --duration 4 --config-dir /tmp/full-keyboard-smoke
```

A second launch only recenters the first instance; it cannot turn an active typing session into a safe test session. Core CTest suites use fake sinks. Input probes are opt-in and require a dedicated receiver or their own exclusively grabbed device. See [building and tests](building.md).

See [languages and system keyboard settings](languages.md) for all profile IDs, Chinese/Korean controls, and the explicit limitations when multiple system layouts are configured.
