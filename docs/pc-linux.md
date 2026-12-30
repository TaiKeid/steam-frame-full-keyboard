# Full Keyboard for SteamVR on Linux

Launch **FullKeyboard** to type into the focused PC application through KDE Plasma on Wayland. Keep the unpacked folder together.

## Launch

1. Run `./FullKeyboard` from `out/pc-linux/FullKeyboard` before or after starting SteamVR. While the window says **Idle**, you can change settings or pair a Steam Frame. If the app is already running, launching it again brings the window forward.
2. Start SteamVR and connect your headset. On Steam Frame, enter PC VR. Look for **Connected to SteamVR** under the app name. If KDE asks for permission to type, check that the prompt names Full Keyboard before allowing access. The **Ready** badge means you can start typing.
3. In SteamVR, open **Desktop**, focus an empty document in a PC application and press the Desktop keyboard button once. Steam's keyboard may appear briefly. Test typing, Shift, a held arrow, and Ctrl+A. Try another language and an emoji. Steam’s streamed dashboard search uses Steam’s own keyboard. Full Keyboard keeps the Steam Frame panel hidden for this request. Other applications’ own VR keyboard requests stay native.
4. **Focus mode** keeps the panel visible when switching dashboard pages. You can type into PC apps only on the Desktop page while the dashboard is open. **Stay open over apps** allows typing into the focused PC app after closing the dashboard. Both switches save immediately. Outside the dashboard, SteamVR Input supplies the pointer and trigger for Valve Index, Oculus Touch (including Quest when reported as Touch) and Vive controllers. Steam Frame controllers retain the component-based pointer. For other controller profiles, bind the **Stay open over apps** aim and click actions in SteamVR or reopen the dashboard to use its laser. Trigger presses can also reach the game underneath.
5. Press **×** in VR to dismiss just the panel. Summon it again with the same Desktop button. **Settings → Use Steam keyboard** gives the request back to Steam when Desktop is selected. By default, closing the **PC window**, choosing **Settings → Quit Full Keyboard**, or exiting SteamVR quits the app.

The top-level `FullKeyboard` points to the keyboard executable in `bin`. Keep it together with `bin`, `lib`, `share` and the manifest. The background guard runs as a separate process of the same executable.

On Steam Frame, you can also open the streamed **Desktop** window directly. With Full Keyboard running on the PC, press the keyboard button under the video to type on that PC. You can leave the SteamVR dashboard closed. This works independently of **Steam Frame Companion mode**, which is for flatscreen Steam Remote Play.

The PC keyboard follows the SteamVR dashboard on every headset, even with **Device sync** off. Move or rotate the dashboard and the keyboard keeps its relative position. Drag the keyboard to change that position.

## Flatscreen Steam Remote Play

To type in a non-VR game or desktop app over Steam Remote Play, use **Steam Frame Companion mode**. Open the keyboard on Steam Frame as usual. The paired PC enters your text in the active window using the same typing method you chose for SteamVR Desktop. After setup you can leave SteamVR closed.

1. Pair once in **Device sync** and finish the initial settings copy in SteamVR. Keep sync enabled on both devices. On Steam Frame, enable **Streaming support**.
2. In the main PC window, turn on **Steam Frame Companion mode**. Before you start streaming, click **Request typing permissions**. Check that the KDE prompt names Full Keyboard, then allow access. If KDE offers to remember your choice, you can avoid repeating this step next time.
3. Start streaming from this PC to Steam Frame using Steam Remote Play. Look for **Connected to Remote Play** in the PC window. Starting or reconnecting a stream won't bring up a permission prompt.
4. Click where you want to type and open Full Keyboard on Steam Frame. You can still type in local headset windows. Ending the stream releases any held keys and disconnects the companion.

The shortcut bar shows the profile for the active PC app, including any **Run** buttons available on that PC. You can share shortcuts and macros between devices. Each PC keeps its own commands, script paths and app assignments. Use **Manage** on Steam Frame to edit the headset's profiles.

Full Keyboard checks for an active stream on your local IPv4 network. The companion needs to identify a single streaming PC. If Wi-Fi blocks discovery broadcasts, it tries the Steam Frame hostname. If that name points to a VPN, it verifies the pairing again at the headset's local streaming address. If the companion can't connect, you can still type through Steam Remote Play as usual. A flatscreen stream won't copy settings or move the VR keyboard between devices.

## Meta keys

The standard layouts use the same Meta keys on every system. The left key shows the Steam Frame symbol and the right key shows the SteamOS symbol. Both keep their usual key actions.

## PC data

| Data | Location |
| --- | --- |
| Settings, app overrides, shortcut profiles and pairing state | `~/.config/framekeyboard-pc/` or `$XDG_CONFIG_HOME/framekeyboard-pc/` when set to an absolute path |
| Steam Frame Companion mode | `companion-enabled` in the PC configuration folder |
| Downloaded speech models | `~/.local/share/framekeyboard-pc/models/` |
| Theme previews | `~/.cache/framekeyboard-pc/theme-previews/` |
| Local Run scripts | `scripts/` inside this PC’s configuration folder |

Replacing the application folder leaves these files in place. The bundled language resources live in the application folder.

To change the distance, hold the movement line and push that hand's thumbstick up or down. Keep the laser on the keyboard. When controller animation stays at rest, the PC build uses SteamVR's vertical scroll events for that drag. These events depend on the dashboard and the controller binding.

## Editing settings on the PC

You can open **Settings** on the PC, in VR or in both places. With both views open, you can see changes in either one as you make them. Choose **Apply** in either view to save and close both, or **Cancel** on the PC to discard the draft and close both. Changes under **Typing methods** take effect immediately, even if you cancel other edits.

By default, closing the main PC window or exiting SteamVR quits Full Keyboard. Turn on **Steam Frame Companion mode** in the main window to keep using the keyboard between SteamVR sessions. This choice applies immediately and only on this PC. Select **?** beside it for help.

With this option on, closing the window minimizes Full Keyboard to the system tray. Click the tray icon or launch Full Keyboard again to reopen it. To exit, right-click the icon and choose **Quit Full Keyboard**. On desktops without a tray, the window minimizes to the taskbar instead.

- Use the mouse wheel or drag the scrollbar in long lists. Press **Esc** or click outside an open dropdown to dismiss it.
- In **Languages and Layouts → Additional languages**, choose a layout and search for a language by name. Drag a language to the insertion line in **Cycle order**, drag within the list to reorder, or drop on **Main language** to change the default. Drag an entry back to the available list to remove it. Press **Esc** to cancel a drag.
- You can also click **+** to add a language, the arrows to reorder, **×** to remove, or a name in the cycle to swap it with the main language.
- In **General → Theme**, click a preview to select it. The gallery stays open so you can compare themes. Go back to keep editing or choose **Apply** to save.
- In **Typing**, turn on **Haptic sounds** to choose the effect and volume on the two segmented controls. The PC mixer lists clicks and previews as **Full Keyboard** application audio. They follow the selected playback device, including VR Link, independently of notification sounds.
- In **Dictation**, choose **This PC** for local recognition or **Self-hosted** for a speech server. A monitor identifies local recognition and a server icon identifies self-hosted recognition. Review the model size before confirming a download. The model row shows its progress and lets you cancel it. **Send** defaults to **Fast**, which sends direct text in batches and types each Ctrl+Shift+U sequence as soon as possible. If an app drops characters, choose 10, 20, 30 or 40 ms between characters. This affects dictation only. If you select **Clipboard paste** for the target app, phrases containing non-ASCII text are pasted together regardless of this delay.

With **Grab to move** enabled, point at the panel before squeezing the grip. The movement line stays available on PC, including when the dashboard reserves a controller's grip.

## PC input and privacy

PC input needs the RemoteDesktop portal, a KWin session with libei keyboard and UTF-8 text support, and permission to follow window activations. The keyboard requests keyboard access alone. A temporary KWin script reports activation changes and application IDs for cancellation and terminal shortcuts. For a focused Gamescope window it also reports the process ID so the keyboard can verify the compositor. It does not read titles or field values. Declining or losing access leaves Steam's keyboard available. For Steam Frame Companion mode, you can retry from the PC window. For SteamVR, quit Full Keyboard and relaunch it.

Full Keyboard registers a hidden, per-user desktop entry in the applications folder under `$XDG_DATA_HOME` (normally `~/.local/share/applications/org.framekeyboard.pc.desktop`) so the portal can name it. The AppImage stores its launcher icon under `$XDG_DATA_HOME/org.framekeyboard.pc/launcher.png` and uses the AppImage itself for the launcher command. This does not enable autostart. If you allow KDE to remember the keyboard-only permission, its restore token is stored in an owner-only file in the PC settings folder. It is never synced. KDE may still require consent again after permission is revoked or cannot be restored.

If you keep **Steam Frame Companion mode** and **Device sync** on, you can reconnect without another permission request. Between streams, Full Keyboard releases held keys and stops sending input and tracking window focus. To end the approved session, turn off the companion or quit Full Keyboard.

The keyboard sends shortcuts and controls as physical presses and releases. A matching plain or shifted ASCII key can also stay physically held. On Linux, Automatic checks KWin for native text input before choosing how to send non-ASCII text and emoji. ASCII text stays direct. Applications that only handle physical keys can ignore those text events. For held letter controls, turn off **Swipe typing** and **Pull for Shift**, which can defer typing until release.

To change how Full Keyboard types in a particular app, switch to that app, return to Full Keyboard and open **Settings → Typing methods**. Choose a method under **Last active app**. You can also change previous choices under **Other apps**. Select **Automatic** to remove an exception.

Changes take effect immediately. Full Keyboard saves them in `input-modes.json` on this PC and never syncs them. **Use Ctrl+Shift+U for Unicode** controls what Automatic does when native text input is unavailable. It's on by default.

- **Automatic** uses Direct when KWin reports native Wayland text support. This works in Kate even when its input method is inactive. For other apps, including those running under XWayland, the keyboard follows your **Use Ctrl+Shift+U for Unicode** setting. It also uses that setting if KWin can't answer. When you switch apps, the new choice applies to the next text you type. In nested Gamescope, Full Keyboard verifies the compositor and sends Unicode through its input method.
- **Direct** always sends UTF-8. Use this for native Qt fields on Wayland.
- **Compatibility** enters non-ASCII characters with Ctrl+Shift+U. It needs an active layout with U, hexadecimal digits and Space available. Unsupported apps can run shortcuts or insert literal codes. Neither method worked in the tested Qt field on XWayland.
- **Clipboard paste** is a last resort if neither method works. For each chunk of text containing non-ASCII characters or emoji, Full Keyboard copies the entire chunk to the PC clipboard and presses the app's paste shortcut. You'll lose the previous clipboard contents, and your clipboard history may keep the new text. Plain ASCII and shortcuts work as usual. This choice applies to both SteamVR and **Steam Frame Companion mode** on this PC.

There is no automatic retry after sending text. The desktop cannot confirm whether a field inserted it.

Cut, Copy and Paste use the target application's shortcuts. Automatic, Direct and Compatibility never copy typed text to the clipboard. Window changes release holds and clear pending input. KDE does not tell the portal which field within an application is focused. During PC input, including Steam Frame Companion mode, neither device learns new words or conversions. The keyboard can still show suggestions. Use a trusted physical keyboard for sensitive fields.

## Sync with Steam Frame

To pair a headset, open **Settings → Device sync** in Full Keyboard on your PC. Pairing controls are available in the PC window, even when you're using SteamVR. Device sync is on by default. You can turn it off on either device without losing your pairings. Turning it back on won't open a pairing window.

1. Select **Start pairing**. If you see several headsets, select yours. A separate Full Keyboard window on Steam Frame will show a six-digit code.
2. Enter the code on your PC and select **Pair**. If you mistype it, try again in the same window. If you closed the window on Steam Frame, select **Pair** again to get a new code. After three incorrect attempts, wait 30 seconds. Choose **Cancel** to stop pairing.
3. Choose **Steam Frame → PC** or **PC → Steam Frame** to decide whose settings and shortcut profiles to use. You can pair before starting SteamVR. Once you choose a direction and start a SteamVR stream, Full Keyboard copies your preferences and profiles and begins downloading any missing speech models. Keyboard handoff works as soon as the paired stream connects.
4. From then on, both devices use the most recently saved settings and profiles. Keep both clocks set automatically. If you're typing or editing settings, Full Keyboard waits for you to finish before applying changes from the other device.

Both devices can remember several links. A check mark identifies the connected device. Settings and shortcut profiles sync only between the PC and headset in the current SteamVR session. To remove one link, press **Unpair** beside its name on either device. This takes effect locally at once. If the other device is offline it can still list the old link until the next contact. You can remove its entry there too.

With sync enabled on both devices, the keyboard follows the selected dashboard page throughout the stream. Switch from a local window on Steam Frame to SteamVR Desktop and an open Steam Frame keyboard moves to the PC. Switch back and the PC keyboard moves to Steam Frame. A closed keyboard stays closed. Ending the stream while using Desktop also returns an open PC keyboard to Steam Frame. You can summon Steam Frame’s keyboard directly in a local window on Steam Frame.

The streamed Steam library and Search belong to the PC, so opening Search does not hand the keyboard to Steam Frame. Steam handles search input directly. No special Steam launch options are needed. Closing the dashboard alone does not switch devices. If the destination dashboard is closed, the incoming keyboard can appear over the scene until you open the dashboard. This leaves your saved **Stay open over apps** choice unchanged.

The keyboard keeps its size and curvature when you switch devices. When you connect, Full Keyboard aligns the centers of the two dashboards and uses your headset position to estimate height and distance. You can turn your head during the switch without moving the keyboard to one side. It then tracks the keyboard relative to the Steam Frame dashboard bar, even if you move it on the PC. That way you can look around before ending the stream and the keyboard still returns to the same spot on your dashboard. If the bar is unavailable or either device runs an older version, Full Keyboard uses the last headset-relative position instead. The handoff sends no held keys, typing target or draft text.

Both sides use local copies of layouts, languages and themes. Sync copies the selected IDs and favorites. Install any custom profiles on both devices before selecting them. Shortcut and macro buttons travel with their profiles. Run buttons, commands, scripts, application assignments, learned words, server addresses, startup and replacement options, absolute room coordinates, and PC input overrides stay local.

A profile containing only **Run** buttons on Steam Frame can appear empty on the PC, and vice versa. In **Manage**, a headset or computer icon marks each remote Run button. Selecting it shows its owning device. You can see the label and owner, but only the owning device can edit the button. To delete it remotely, choose **Delete**, confirm the warning and save. Sync shares the label, device name and identifiers. Scripts and commands remain on the device that runs them. The editor warns when a profile has buttons available only on other devices. Confirming deletion and saving removes the profile on paired devices when they next sync. This leaves script files on disk.

Turn on **Settings → General → Hide empty profiles** to skip profiles with no usable buttons in this device’s picker and automatic selection. They remain available under **Manage**. Each device keeps its own choice, off by default.

Dictation settings and speech model files stay local. During setup only, choosing **Steam Frame → PC** while Steam Frame uses **On device** selects **This PC** and downloads any missing speech models on the PC. This can use several hundred MB. Later changes and model deletions affect only the device you use. Local recognition runs on that device’s CPU. Settings sync carries no speech audio or typing. During a companion session, the keyboard sends input to the streaming PC over a separate paired connection.

The PC looks for the Steam Frame over the local network via UDP discovery and the hostnames `steam-frame` and `steam-frame.local`. The Steam Frame worker listens on UDP and TCP port 48732 while enabled. It uses Python 3, OpenSSL and TLS 1.3. Pairing state is private to each settings folder under `.sync`. **Settings → Device sync** shows connection and pairing status. When sync is off the app can still manage saved pairings locally without network access.

On Linux the PC checks the remote SteamVR headset identity against the pairing. Steam Frame checks for a connected VR Link socket on UDP port 10400. The PC verifies that the stream destination is one of its own addresses, so discovery can use a different interface. If either runtime signal is missing or ambiguous, the devices stay paired and skip the transfer.

## Optional startup

With **Steam Frame Companion mode** off, each launch waits for one SteamVR session and exits when that session ends. To register this folder for future sessions, run `./FullKeyboard --enable-autostart` while SteamVR is running. Before moving or deleting the folder, use `./FullKeyboard --disable-autostart` from the same location. These commands only configure startup. SteamVR starts the same PC typing app, subject to the same keyboard permission.

## Checks

SteamVR may use its older keyboard when the Steam dashboard fails to load. Either renderer can hand a Desktop request to Full Keyboard. If both are visible at once, Full Keyboard leaves the request with Steam. The keyboard cannot restore a missing Steam dashboard.

Run `./FullKeyboard --check-window` on the PC to show the status window for one second without SteamVR or an input permission request. This checks the real desktop display path, which the offscreen renderer and dummy video tests cannot validate.

`./FullKeyboard --check` loads the profiles and renders offscreen without initializing SteamVR. For a live test, use a normal desktop session with the native Linux Steam client, a working Vulkan driver and SteamVR. The package relies on a compatible system C/C++ runtime, display and graphics stack, fonts and XKB data. Dictation uses the host's Python 3 and PipeWire recorder. SteamOS replacement, the Steam Frame updater and game streaming integration are excluded.

The background guard only handles new requests from the visible SteamVR Desktop overlay. With the dashboard open, Desktop must be the active tab. With it closed, the streamed Desktop window must have its own keyboard control. It waits for the matching close event and checks both native panels are hidden. The VR process must present its keyboard and acknowledge that request. On a stall, failure or explicit fallback, the guard tries to reopen the stock keyboard for the same selected Desktop. A competing request always wins. Only an already active panel can stay open across dashboard changes. OpenVR's hide call has no target argument. A race between the final event check and that call remains possible.

## Build

The PC target uses `libsystemd` for its D-Bus connection to the desktop portal and tray. With libeis 1.6 or newer, the `pc-input` host test exercises the input backend against an isolated receiver.

Run `scripts/package-pc-linux.sh` from a Linux x86-64 development checkout with the host dependencies in [building.md](https://github.com/TaiKeid/steam-frame-full-keyboard/blob/main/docs/building.md). Set the host engine paths and the pinned simulator dictionary roots as for the simulator. You can also point `FRAMEKEYBOARD_DICTIONARY_ROOT` at a previously staged simulator AppDir containing all three pinned dictionaries. The separate build tree is `build/pc-linux`. The unpacked output is `out/pc-linux/FullKeyboard`, with its launcher named `FullKeyboard`. This is a local test package for a compatible PC.
