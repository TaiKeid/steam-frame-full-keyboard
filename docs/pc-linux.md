# Full Keyboard for SteamVR on Linux

Launch **FullKeyboard** to type into the focused PC application through KDE Plasma on Wayland. Keep the unpacked folder together.

## Launch

1. Run `./FullKeyboard` from `out/pc-linux/FullKeyboard` before or after starting SteamVR. While waiting, you can edit **Settings** and pair a Steam Frame. A second launch raises the same window.
2. Start SteamVR and connect your headset. If using Steam Frame, enter PC VR. Full Keyboard connects automatically. Approve the desktop keyboard control request. The window should say **PC typing** and **Ready**.
3. In SteamVR, open **Desktop**, focus an empty document in a PC application and press the Desktop keyboard button once. Steam's keyboard may appear briefly. Test typing, Shift, a held arrow, and Ctrl+A. Try another language and an emoji. Steam’s streamed dashboard search uses Steam’s own keyboard. Full Keyboard keeps the Steam Frame panel hidden for this request. Other applications’ own VR keyboard requests stay native.
4. **Focus mode** keeps the panel visible when switching dashboard pages. PC typing pauses on other Steam pages. **Stay open over apps** allows typing into the focused PC app after closing the dashboard. Both switches save immediately. Outside the dashboard, SteamVR Input supplies the pointer and trigger for Valve Index, Oculus Touch (including Quest when reported as Touch) and Vive controllers. Steam Frame controllers retain the component-based pointer. For other controller profiles, bind the **Stay open over apps** aim and click actions in SteamVR or reopen the dashboard to use its laser. Trigger presses can also reach the game underneath.
5. Press **×** in VR to dismiss just the panel. Summon it again with the same Desktop button. **Settings → Use Steam keyboard** gives the request back to Steam when Desktop is selected. By default, closing the **PC window**, choosing **Settings → Quit Full Keyboard**, or exiting SteamVR quits the app.

The top-level `FullKeyboard` points to the keyboard executable in `bin`. Keep it together with `bin`, `lib`, `share` and the manifest. The background guard runs as a separate process of the same executable.

## Flatscreen Steam Remote Play

The experimental companion lets Steam Frame show Full Keyboard while the paired PC delivers text and keyboard shortcuts to its focused window. It uses the same PC Unicode choices as SteamVR Desktop. You can leave SteamVR off.

1. Pair once in **Device sync** and finish the initial settings copy in SteamVR. Keep sync enabled on both devices. On Steam Frame, enable **Streaming support**.
2. On the PC main window, turn on **Companion mode**. It starts off and saves only on this PC. Before streaming, click **Allow keyboard access**. Check that KDE names Full Keyboard and approve keyboard access. You can let KDE remember that choice if offered.
3. Start a flatscreen Steam Remote Play stream from that PC. The status window shows **Steam Remote Play** while connected. Connecting or reconnecting a stream does not request permission.
4. Open Full Keyboard on the stream. Steam Frame continues handling its local windows. Closing the stream releases held keys and disconnects the companion.

The shortcut bar follows the focused PC application. Picks and assignments made on the stream belong to this PC. The bar combines shared keys and macros with Run buttons that are already known to Steam Frame and available on this PC. A press refers to an existing button on the displayed PC profile. Commands and script paths stay on the PC. **Manage** still edits the Steam Frame model and retains its device ownership rules.

The first implementation targets direct IPv4 LAN streams with one identifiable PC. If broadcast discovery gets no reply, the PC checks the Steam Frame hostname. When that name uses a VPN, the paired headset can supply its local streaming address. The PC verifies the same pairing again on the direct connection. The PC checks for an active stream before opening a companion session. Sharing a network alone does not enable PC input. An unavailable companion leaves Steam’s existing stream keyboard path in place. The companion does not take over VR panel placement, run a settings copy or change another computer’s preferences.

## Meta keys

The standard layouts use the same Meta keys on every system. The left key shows the Steam Frame symbol and the right key shows the SteamOS symbol. Both keep their usual key actions.

## PC data

| Data | Location |
| --- | --- |
| Settings, app overrides, shortcut profiles and pairing state | `~/.config/framekeyboard-pc/` or `$XDG_CONFIG_HOME/framekeyboard-pc/` when set to an absolute path |
| Companion mode enabled | `companion-enabled` in the PC configuration folder |
| Downloaded speech models | `~/.local/share/framekeyboard-pc/models/` |
| Theme previews | `~/.cache/framekeyboard-pc/theme-previews/` |
| Local Run scripts | `scripts/` inside this PC’s configuration folder |

Replacing the application folder leaves these files in place. The bundled language resources live in the application folder.

To change the distance, hold the movement line and push that hand's thumbstick up or down. Keep the laser on the keyboard. When controller animation stays at rest, the PC build uses SteamVR's vertical scroll events for that drag. These events depend on the dashboard and the controller binding.

## Editing settings on the PC

Choose **Settings** in the PC window. The PC and VR views open independently and edit the same draft. **Apply** in either saves the shared changes and closes both. **Cancel** in the PC editor discards the draft and closes both. Closing the main status window quits the app unless **Companion mode** is enabled.

The main window’s **Companion mode** checkbox starts off and saves immediately on this PC. The **?** button explains the option. When enabled, Full Keyboard stays open between SteamVR sessions. Closing the main window hides it in the system tray. If the desktop has no tray, the window minimizes instead. Click the tray icon or launch Full Keyboard again to restore the window. Right-click the icon and choose **Quit Full Keyboard** to exit.

- Use the mouse wheel or drag the scrollbar in long lists. Press **Esc** or click outside an open dropdown to dismiss it.
- In **Languages and Layouts → Additional languages**, choose a layout and search for a language by name. Drag a language to the insertion line in **Cycle order**, drag within the list to reorder, or drop on **Main language** to change the default. Drag an entry back to the available list to remove it. Press **Esc** to cancel a drag.
- You can also click **+** to add a language, the arrows to reorder, **×** to remove, or a name in the cycle to swap it with the main language.
- In **General → Theme**, click a preview to select it. The gallery stays open so you can compare themes. Go back to keep editing or choose **Apply** to save.
- In **Typing**, turn on **Haptic sounds** to choose the effect and volume on the two segmented controls. The PC mixer lists clicks and previews as **Full Keyboard** application audio. They follow the selected playback device, including VR Link, independently of notification sounds.
- In **Dictation**, choose **This PC** for local recognition or **Self-hosted** for a speech server. A monitor identifies local recognition and a server icon identifies self-hosted recognition. Review the model size before confirming a download. The model row shows its progress and lets you cancel it. **Send** defaults to **Fast**, which sends direct text in batches and types each Ctrl+Shift+U sequence as soon as possible. If an app drops characters, choose 10, 20, 30 or 40 ms between characters. This affects dictation only. If you select **Clipboard paste** for the target app, phrases containing non-ASCII text are pasted together regardless of this delay.

With **Grab to move** enabled, point at the panel before squeezing the grip. The movement line stays available on PC, including when the dashboard reserves a controller's grip.

## PC input and privacy

PC input needs the RemoteDesktop portal, a KWin session with libei keyboard and UTF-8 text support, and permission to follow window activations. The keyboard requests keyboard access alone. A temporary KWin script reports activation changes and application IDs for cancellation and terminal shortcuts. For a focused Gamescope window it also reports the process ID so the keyboard can verify the compositor. It does not read titles or field values. Declining or losing access leaves Steam's keyboard available. For Companion mode you can retry from the PC window. For SteamVR, quit Full Keyboard and relaunch it.

Full Keyboard registers a hidden, per-user desktop entry in the applications folder under `$XDG_DATA_HOME` (normally `~/.local/share/applications/org.framekeyboard.pc.desktop`) so the portal can name it. This does not enable autostart. If you allow KDE to remember the keyboard-only permission, its restore token is stored in an owner-only file in the PC settings folder. It is never synced. KDE may still require consent again after permission is revoked or cannot be restored.

Between streams, the approved companion session stays open while Companion mode and device sync remain enabled. Held keys are released, emulation stops and the app stops tracking window focus. Disable Companion mode or quit to end the session.

The keyboard sends shortcuts and controls as physical presses and releases. A matching plain or shifted ASCII key can also stay physically held. On Linux, Automatic checks KWin for native text input before choosing how to send non-ASCII text and emoji. ASCII text stays direct. Applications that only handle physical keys can ignore those text events. For held letter controls, turn off **Swipe typing** and **Pull for Shift**, which can defer typing until release.

Open **Settings → Application modes** and toggle **Use Ctrl+Shift+U for Unicode** to choose the fallback for Automatic. The switch starts on. To set an exception, choose a mode for the last focused application and return focus to it. You can also edit saved overrides here before starting SteamVR. Changes take effect immediately and stay on this PC in `input-modes.json`, outside the shared settings draft and device sync.

- **Automatic** is the default and removes a saved override. For games running in a nested Gamescope window it sends non-ASCII text through Gamescope’s input method. Full Keyboard checks that the focused process owns the socket and stops if the compositor cannot accept input. For other apps Full Keyboard asks KWin whether the focused client supports native Wayland text input. If it does, Automatic sends UTF-8 directly, even when the input method is inactive, as it can be in Kate. Otherwise it follows the switch above, including when KWin cannot answer. Detection updates as you switch apps or fields. A delivery already in progress keeps the same method. Automatic never uses the clipboard.
- **Direct** always sends UTF-8. Use this for native Qt fields on Wayland.
- **Compatibility** enters non-ASCII characters with Ctrl+Shift+U. It needs an active layout with U, hexadecimal digits and Space available. Unsupported apps can run shortcuts or insert literal codes. Neither method worked in the tested Qt field on XWayland.
- **Clipboard paste** is an opt-in fallback for apps that reject both methods. Full Keyboard replaces the PC clipboard with each text chunk containing non-ASCII characters, including emoji and mixed-language phrases, then uses the app’s paste shortcut. ASCII-only text and physical shortcuts stay direct. The previous clipboard is never read or restored. Clipboard history may retain this text. This mode applies to SteamVR and Companion mode on this PC.

There is no automatic retry after sending text. The desktop cannot confirm whether a field inserted it.

Cut, Copy and Paste use the target application's shortcuts. Automatic, Direct and Compatibility never copy typed text to the clipboard. Window changes release holds and clear pending input. KDE does not tell the portal which field within an application is focused. Word and conversion learning are disabled for PC input, but the keyboard can still show suggestions. Use a trusted physical keyboard for sensitive fields.

## Sync with Steam Frame

Run the sync-enabled build on both devices. The switch in **Settings → Device sync** starts on. Manage pairing in the PC window. In SteamVR the PC keyboard shows only a reminder to use the PC app. You can turn it off on either device to pause sync and keep the saved pairings. Turning it back on never opens a code window.

1. Open **Settings → Device sync** in the PC window and press **Start pairing**. If several unpaired headsets respond, select the one to pair. A window opens on Steam Frame with a six-digit code. The local keyboard can stay hidden.
2. Enter those six digits on the PC and press **Pair**. An incorrect entry leaves the same window open for another attempt. If you close the Steam Frame window, press **Pair** again on the PC to get a fresh code. After three incorrect attempts, wait 30 seconds before starting again. **Cancel pairing** ends the request.
3. Choose **Steam Frame → PC** or **PC → Steam Frame** to decide which saved preferences and shortcut profiles to use first. You can pair before starting SteamVR. The first copy waits for that Steam Frame to stream from that PC. Keyboard handoff and dashboard following work as soon as the paired stream connects, even while you decide which preferences to copy. Settings, shortcut profiles and speech model downloads wait for that choice.
4. After the first copy, the latest saved set wins. An untouched editor follows incoming changes. Pending edits, composition or typing defer incoming changes. Keep both system clocks set automatically.

Both devices can remember several links. A check mark identifies the connected device. Only the current SteamVR connection exchanges settings and shortcut profiles. To remove one link, press **Unpair** beside its name on either device. This takes effect locally at once. If the other device is offline it can still list the old link until the next contact. You can remove its entry there too.

With sync enabled on both devices, the keyboard follows the selected dashboard page throughout the stream. Switch from a local window on Steam Frame to SteamVR Desktop and an open Steam Frame keyboard moves to the PC. Switch back and the PC keyboard moves to Steam Frame. A closed keyboard stays closed. Ending the stream while using Desktop also returns an open PC keyboard to Steam Frame. You can summon Steam Frame’s keyboard directly in a local window on Steam Frame.

The streamed Steam library and Search belong to the PC, so opening Search does not hand the keyboard to Steam Frame. Steam handles search input directly. No special Steam launch options are needed. Closing the dashboard alone does not switch devices. If the destination dashboard is closed, the incoming keyboard can appear over the scene until you open the dashboard. This leaves your saved **Stay open over apps** choice unchanged.

The paired PC panel follows the SteamVR dashboard. Size and bend travel with the panel. When connecting or switching pages, the keyboard uses its position relative to the headset at that instant, then follows the destination dashboard. This accounts for the different heights of the SteamVR Desktop and Gamescope bar. Each side uses its own tracking space. If a link drops, the other device can use the last headset-relative placement saved when the keyboard moved. Looking around alone does not send new placement updates. The handoff sends no held keys, typing target or draft text.

Both sides use local copies of layouts, languages and themes. Sync copies the selected IDs and favorites. Install any custom profiles on both devices before selecting them. Shortcut and macro buttons travel with their profiles. Run buttons, commands, scripts, application assignments, learned words, server addresses, startup and replacement options, absolute room coordinates, and PC input overrides stay local.

A profile containing only **Run** buttons on Steam Frame can appear empty on the PC, and vice versa. In **Manage**, a headset or computer icon marks each remote Run button. Selecting it shows its owning device. You can see the label and owner, but only the owning device can edit the button. To delete it remotely, choose **Delete**, confirm the warning and save. Sync shares the label, device name and identifiers. Scripts and commands remain on the device that runs them. The editor warns when a profile has buttons available only on other devices. Confirming deletion and saving removes the profile on paired devices when they next sync. This leaves script files on disk.

Turn on **Settings → General → Hide empty profiles** to skip profiles with no usable buttons in this device’s picker and automatic selection. They remain available under **Manage**. Each device keeps its own choice, off by default.

Dictation settings and speech model files stay local. During setup only, choosing **Steam Frame → PC** while Steam Frame uses **On device** selects **This PC** and downloads any missing speech models on the PC. This can use several hundred MB. Later changes and model deletions affect only the device you use. Local recognition runs on that device’s CPU. Settings sync carries no speech audio or typing. During a companion session, the keyboard sends input to the streaming PC over a separate paired connection.

The PC looks for the Steam Frame over the local network via UDP discovery and the hostnames `steam-frame` and `steam-frame.local`. The Steam Frame worker listens on UDP and TCP port 48732 while enabled. It uses Python 3, OpenSSL and TLS 1.3. Pairing state is private to each settings folder under `.sync`. **Settings → Device sync** shows connection and pairing status. When sync is off the app can still manage saved pairings locally without network access.

On Linux the PC checks the remote SteamVR headset identity against the pairing. Steam Frame checks for a connected VR Link socket on UDP port 10400. The PC verifies that the stream destination is one of its own addresses, so discovery can use a different interface. If either runtime signal is missing or ambiguous, the devices stay paired and skip the transfer.

## Optional startup

With **Companion mode** off, each launch waits for one SteamVR session and exits when that session ends. To register this folder for future sessions, run `./FullKeyboard --enable-autostart` while SteamVR is running. Before moving or deleting the folder, use `./FullKeyboard --disable-autostart` from the same location. These commands only configure startup. SteamVR starts the same PC typing app, subject to the same keyboard permission.

## Checks

SteamVR may use its older keyboard when the Steam dashboard fails to load. Either renderer can hand a Desktop request to Full Keyboard. If both are visible at once, Full Keyboard leaves the request with Steam. The keyboard cannot restore a missing Steam dashboard.

Run `./FullKeyboard --check-window` on the PC to show the status window for one second without SteamVR or an input permission request. This checks the real desktop display path, which the offscreen renderer and dummy video tests cannot validate.

`./FullKeyboard --check` loads the profiles and renders offscreen without initializing SteamVR. For a live test, use a normal desktop session with the native Linux Steam client, a working Vulkan driver and SteamVR. The package relies on a compatible system C/C++ runtime, display and graphics stack, fonts and XKB data. Dictation uses the host's Python 3 and PipeWire recorder. SteamOS replacement, the Steam Frame updater and game streaming integration are excluded.

The background guard acts only on fresh Desktop keyboard openings while that overlay is active and visible. It waits for the matching close event and checks both native panels are hidden. The VR process must present its keyboard and acknowledge that request. On a stall, failure or explicit fallback, the guard tries to reopen the stock keyboard for the same selected Desktop. A competing request always wins. Only an already active panel can stay open across dashboard changes. OpenVR's hide call has no target argument. A race between the final event check and that call remains possible.

## Build

The PC target uses `libsystemd` for its D-Bus connection to the desktop portal and tray. With libeis 1.6 or newer, the `pc-input` host test exercises the input backend against an isolated receiver.

Run `scripts/package-pc-linux.sh` from a Linux x86-64 development checkout with the host dependencies in [building.md](https://github.com/TaiKeid/steam-frame-full-keyboard/blob/main/docs/building.md). Set the host engine paths and the pinned simulator dictionary roots as for the simulator. You can also point `FRAMEKEYBOARD_DICTIONARY_ROOT` at a previously staged simulator AppDir containing all three pinned dictionaries. The separate build tree is `build/pc-linux`. The unpacked output is `out/pc-linux/FullKeyboard`, with its launcher named `FullKeyboard`. This is a local test package for a compatible PC.
