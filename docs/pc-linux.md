# Full Keyboard for SteamVR on Linux

The experimental PC app types into the focused window on a Linux x86-64 computer running **KDE Plasma on Wayland**. You can use SteamVR Desktop without a Steam Frame. Pairing is optional.

| What you want to do | Where to start |
| --- | --- |
| Type into a PC app from VR | [Open the keyboard in SteamVR Desktop](#launch) |
| Keep your keyboard in the same place when switching between Steam Frame and PC windows | [Pair the two devices](#sync-with-steam-frame) |
| Type in a flatscreen game streamed to Steam Frame | [Set up Steam Frame Companion mode](#flatscreen-steam-remote-play) |
| Fix missing emoji or letters that appear as numbers | [Choose a typing method for the app](#pc-input-and-privacy) |

## Launch

Use the PC build on your computer. The `aarch64` installer runs on Steam Frame. The desktop simulator only types into its own test field.

- For the **AppImage**, make the file executable in your file manager and open it. If you prefer a terminal, run `chmod +x Full_Keyboard-x86_64.AppImage` once, then `./Full_Keyboard-x86_64.AppImage`.
- If you have the **unpacked folder**, open `FullKeyboard` at the top level or run `./FullKeyboard` there. Keep the launcher, `bin`, `lib`, `share` and the SteamVR manifest together. The keyboard starts its own recovery helper.

You can start Full Keyboard before or after SteamVR. While the PC window says **Idle**, you can edit settings or pair a headset. Opening the app again brings the existing window forward.

1. Start SteamVR and connect your headset. On Steam Frame, enter PC VR. Look for **Connected to SteamVR** in the PC window.
2. If KDE asks for typing access, check that the request names **Full Keyboard** before allowing it. **Ready** means the keyboard can send input.
3. Open **Desktop** in SteamVR. Click in a text field in a PC app, then press the Desktop keyboard button. On Steam Frame you can also use the keyboard button below the streamed Desktop window with the dashboard closed.
4. Press **×** to dismiss the panel. To switch back to Steam's keyboard while Desktop is selected, choose **Settings → Use Steam keyboard**.

Steam's keyboard may flash briefly when you press the button. Steam handles **Search** in the streamed Steam dashboard and keyboard requests from other VR apps. To type into a game that accepts desktop keyboard input, focus its PC window and select the text field first.

### Move the keyboard and keep it open

The keyboard follows the local SteamVR dashboard, even without a paired Steam Frame. Unpin it and drag the line below the keys to move it. Push the same hand's thumbstick up or down to change the distance. With **Grab to move** on, you can also point at the panel and squeeze the grip. The line still works if the dashboard reserves the grip.

**Focus mode** keeps the keyboard visible when you switch dashboard pages. While the dashboard is open, return to Desktop to type into PC apps. **Stay open over apps** lets you keep typing after closing the dashboard. Both switches save immediately.

Outside the dashboard, Steam Frame uses its controller pointers. Full Keyboard includes SteamVR bindings for Valve Index, Oculus Touch, Quest controllers reported as Touch, and Vive. For other profiles, bind the **Stay open over apps** aim and click actions in SteamVR or reopen the dashboard to use its laser. The game underneath may also receive trigger presses.

## Sync with Steam Frame

Install compatible builds of Full Keyboard on both devices. The Steam Frame release 0.22.1 predates pairing. **Device sync** is on by default, but pairing starts only when you request it.

1. On the PC, open **Settings → Device sync → Start pairing**. Choose your headset if several appear. Use the desktop window for this step. In VR, the PC's **Device sync** card only displays instructions.
2. Enter the six digits from the Full Keyboard window on Steam Frame and click **Pair**. If you closed the code window, click **Pair** to show a new code. After three incorrect attempts, wait 30 seconds before trying again.
3. Choose the copy direction. **Steam Frame → PC** starts both devices with the headset's shared settings and profiles. **PC → Steam Frame** uses the PC's instead. If you copy from Steam Frame with **On device** dictation selected, the PC also switches to **This PC** and downloads missing speech models, up to about 588 MB.
4. Connect Steam Frame to this PC in SteamVR to finish the initial copy. A check mark identifies the active pairing. You can pair before starting SteamVR.

After setup, the most recent save wins during a paired SteamVR stream. Set both clocks automatically. Full Keyboard waits while you type. If you have unsaved changes, apply or discard them to let sync resume.

| Shared during a paired SteamVR stream | Kept separately on each device |
| --- | --- |
| Main keyboard, additional languages, theme selection, typing preferences and feedback settings | Custom layout, language and theme files, learned words and conversions |
| Shortcut profiles, key combinations, macros and the labels and owners of **Run** buttons | Commands, scripts, app assignments and **Hide empty profiles** |
| Open or closed state, relative position, size and curvature | Room coordinates, pin, **Focus mode**, **Stay open over apps** and startup settings |

Install custom layouts, languages and themes on both devices before selecting them. After the first copy, dictation settings are independent. Each device keeps its own speech models and server addresses. Deleting a model on one leaves the other copy in place. PC typing methods never sync.

You can pair several devices. Only the current SteamVR connection syncs settings. Switch off **Device sync** on either end to pause sharing without forgetting the pairing. Choose **Unpair** beside a device on either end to remove it. An offline device can still list the old pairing until the next contact.

### Switch between dashboards

Leave the keyboard open on Steam Frame and switch to the PC desktop. The PC keyboard takes its place. Return to a local window or end the stream and the headset keyboard comes back. A closed keyboard stays closed. Closing the dashboard alone doesn't switch devices.

Full Keyboard lines up the two dashboards and keeps any deliberate sideways offset or tilt. Moving the keyboard on the PC changes where it returns on Steam Frame. If the dashboard bar is unavailable, the keyboard uses its last position relative to the headset. It can appear over the scene until the dashboard opens without changing **Stay open over apps**. Held keys, the focused field and unfinished text don't move between devices.

### Shared shortcuts

A **Run** button works on the device where you created it. In **Manage**, a headset or monitor marks a button from another device. Select it to see the owner. Edit it on that device, or confirm **Delete** and save to remove it on the next sync. Deleting a shared profile also deletes its buttons on paired devices. Script files stay on disk.

A profile made entirely of another device's Run buttons can look empty. Turn on **Settings → General → Hide empty profiles** to skip these profiles in the picker and automatic selection. You can still edit them in **Manage**.

## Flatscreen Steam Remote Play

Use **Steam Frame Companion mode** to type directly into the active PC window while streaming a non-VR game or app to Steam Frame. The headset displays the keyboard. The PC handles typing, including the [method you chose for that app](#pc-input-and-privacy).

1. [Pair the devices](#sync-with-steam-frame) and finish the first copy in SteamVR. Leave **Device sync** on at both ends. If exiting SteamVR closed Full Keyboard, reopen it on the PC.
2. On Steam Frame, turn on **Settings → Integration → Replace native keyboard** and **Streaming support**. Restart SteamOS if prompted.
3. With SteamVR closed, turn on **Steam Frame Companion mode** in the main PC window. If **Request typing permissions** appears, click it before starting the stream. Check that KDE names Full Keyboard. If KDE offers to remember your choice, you can allow future sessions to reuse it.
4. Start Steam Remote Play from this PC to Steam Frame. Look for **Connected to Remote Play** on the PC. Click where you want to type and open the keyboard on Steam Frame.

The shortcut bar follows the focused PC app and offers that PC's Run buttons. Local headset windows still use the headset keyboard. If you disable or quit the companion, or the connection drops, ordinary Remote Play input takes over. Full Keyboard can reconnect during the same stream. Changing the destination releases held keys.

Companion mode needs an active flatscreen Steam Remote Play stream to the paired headset. The companion stays idle when the devices merely share a network. Starting a stream won't copy settings, open a pairing window or prompt for typing access. Other clients such as Moonlight use their own input paths.

### Close or quit the app

By default, closing the main PC window or exiting SteamVR quits Full Keyboard. With Companion mode on, the PC app keeps running after SteamVR exits. Closing the window minimizes it to the tray, or to the taskbar if there's no tray. Click the tray icon or launch the app again to reopen it. To quit, right-click the icon and choose **Quit Full Keyboard**. You can also turn off Companion mode and close the window.

## PC input and privacy

Start with **Automatic**. To change one app, focus it, switch back to Full Keyboard and open **Settings → Typing methods**. Check the name under **Last active app** before making your choice. **Other apps** lists saved exceptions. Select **Automatic** to remove one. Changes apply immediately on this PC in both SteamVR and Companion mode.

| Method | How it sends non-ASCII text and emoji |
| --- | --- |
| **Automatic** | Uses native text input when KWin reports support, including in Kate. In a verified nested Gamescope window it uses Gamescope's input method. Otherwise it follows **Use Ctrl+Shift+U for Unicode**, on by default. |
| **Direct** | Sends UTF-8 text. Try this if you see hexadecimal codes instead of letters. Apps that accept only key presses may ignore it. |
| **Compatibility** | Types each Unicode code with Ctrl+Shift+U. The app must support that shortcut and the active layout must provide U, the hexadecimal digits and Space. |
| **Clipboard paste** | Copies the whole phrase if it contains any non-ASCII characters, then presses the app's paste shortcut. Use this only if the other methods fail and the app accepts pasted text. |

**Clipboard paste replaces your clipboard.** A clipboard manager may retain the phrase. Plain ASCII, held keys and shortcuts still work normally. Full Keyboard never selects Clipboard paste automatically. It cannot tell whether a field accepted text, so it won't try a second method after sending it.

Cut, Copy and Paste use the target app's shortcuts. For games that need a held letter, turn off **Swipe typing** and **Pull for Shift** if the key doesn't register until release. If a layout change interrupts a shortcut, release the keys and try again after the layout switches.

### Permissions and focus

Full Keyboard requests keyboard access through KDE's RemoteDesktop portal. A temporary KWin script tracks window changes and app IDs so Full Keyboard can release held keys and choose the right typing method. It also checks the process ID of a focused Gamescope window. It doesn't read window titles or field contents. KDE can't tell Full Keyboard which field within a window has focus. Use a trusted physical keyboard for sensitive fields.

Suggestions are available during PC input, but neither keyboard learns new words or conversions while the PC handles typing. Settings sync carries no typed text or recorded audio. Companion mode sends your input to the paired streaming PC over a separate connection.

A hidden desktop entry lets KDE identify Full Keyboard. KDE can ask again if a saved permission expires or is revoked. Between Remote Play streams the companion stops tracking focus and sending input. Turn off Companion mode or quit Full Keyboard to end its session.

## Editing settings on the PC

Open Settings on your monitor, in VR or both. Opening one view leaves the other closed. When both are open, they share a draft. **Apply** saves and closes both views. **Cancel** or backing out of Settings discards the draft in both. Changes under **Typing methods** take effect immediately even if you cancel other edits.

- Under **Languages and Layouts → Additional languages**, choose a layout and search by name. Drag a language into **Cycle order**, move it within the list or drop it on **Main language**. Drag it back to the available list to remove it. Press Esc to cancel a drag. You can also use **+**, the arrows and **×**. Click a name in the cycle to make it the main language.
- Under **General → Theme**, click a preview. The gallery stays open while you compare themes. Go back to keep editing or choose **Apply**.
- Under **Typing → Haptic sounds**, choose an effect and volume. Clicks play through the selected PC audio output, including VR Link. Look for **Full Keyboard** in the application mixer.
- Under **Dictation**, choose **This PC** for recognition on the PC's CPU or **Self-hosted** for your speech server. You can check the model size and cancel a download. **Send** defaults to **Fast**. If an app drops characters, try 10, 20, 30 or 40 ms. This delay affects dictation only. Clipboard paste sends a mixed-language phrase together.

## Checks

SteamVR can use either its current or legacy keyboard for Desktop. If both are visible, Full Keyboard leaves the request with Steam.

| Symptom | What to check |
| --- | --- |
| The Desktop window has controls but the video is transparent | Check whether SteamVR can show Desktop with Full Keyboard closed. If it stays blank after reconnecting, save your work, exit SteamVR, restart the PC Steam client and try Desktop again. Full Keyboard doesn't capture the screen. |
| Steam's keyboard opens | Confirm **Connected to SteamVR** and **Ready**. Click the Desktop keyboard button after the app is ready. Steam Search and other apps' own VR keyboards stay native. |
| KDE denied access or the window says **Unavailable** | Use a KDE Plasma Wayland session. For SteamVR, quit and relaunch Full Keyboard. For Companion mode, use **Request typing permissions** before starting the stream. |
| The headset isn't listed | Check **Device sync** on both devices and allow local network discovery. Start pairing from the PC window. |
| Companion mode stays idle | Finish the first copy in SteamVR. Check typing permission and confirm the paired PC is hosting the current flatscreen Steam Remote Play stream. |
| Dictation stopped when focus changed | Check what arrived in the original window. Select the intended field and press Enter to resume the remaining text or Esc to discard it. |

For a launch check without VR or a typing permission request, pass `--check` to load profiles and render offscreen or `--check-window` to show the PC window briefly. For example, run `./Full_Keyboard-x86_64.AppImage --check-window` or `./FullKeyboard --check`.

## Optional startup

To start the **unpacked** app with SteamVR, keep the folder in a permanent location. With SteamVR running, open a terminal there and run `./FullKeyboard --enable-autostart`. Before moving or removing it, run `./FullKeyboard --disable-autostart`. These commands register the folder's SteamVR manifest. An AppImage mounts in a temporary directory, so use the unpacked build for registration.

## Meta keys

The left Meta key shows the Steam Frame symbol and the right one shows the SteamOS symbol on every system. Both keys keep their usual actions.

## PC data

Replacing the AppImage or unpacked folder leaves your settings and downloaded models in place.

| Data | Location |
| --- | --- |
| Preferences, placement and shortcut profiles | `~/.config/framekeyboard-pc/`, or `$XDG_CONFIG_HOME/framekeyboard-pc/` if set to an absolute path |
| Typing methods, Companion mode and local scripts | `input-modes.json`, `companion-enabled` and `scripts/` in that configuration folder |
| Pairings and the saved KDE permission | `.sync/` and `keyboard-portal.restore` in that folder. The permission file stays private to this PC. |
| Downloaded speech models | `~/.local/share/framekeyboard-pc/models/` |
| Theme previews | `~/.cache/framekeyboard-pc/theme-previews/` |
| KDE identification and AppImage icon | `applications/org.framekeyboard.pc.desktop` and `org.framekeyboard.pc/launcher.png` under `$XDG_DATA_HOME`, normally `~/.local/share` |

### Network requirements

Steam Frame listens on UDP and TCP port 48732 while Device sync is enabled. Discovery uses local IPv4 broadcasts and the names `steam-frame` and `steam-frame.local`. Pairing and sync use Python 3, OpenSSL and TLS 1.3. Turning off sync on Steam Frame stops the listeners.

For SteamVR, Full Keyboard checks the headset identity, the active VR Link connection on UDP port 10400 and the streaming PC's address. For Remote Play it must identify a single paired streaming PC. If it can't verify the connection, your devices stay paired and the keyboard continues using the ordinary input path.

## Build

In a Linux x86-64 checkout, follow the host dependency and engine instructions in `docs/building.md`. Run `scripts/package-pc-linux.sh` from the repository root. It builds in `build/pc-linux` and creates the unpacked launcher at `out/pc-linux/FullKeyboard/FullKeyboard`.

SteamVR Desktop needs the native Linux Steam client, SteamVR, Vulkan, system fonts and XKB data. Desktop input requires KWin, the RemoteDesktop portal and libei keyboard and UTF-8 support. Dictation uses Python 3 and PipeWire.
