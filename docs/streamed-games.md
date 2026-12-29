# Streamed PC games and apps

How you open the stream determines which keyboard handles input.

| Where you are typing | What to use |
| --- | --- |
| A PC window on SteamVR Desktop | Run [Full Keyboard on the Linux PC](pc-linux.md#launch) and press the Desktop keyboard button. This also works in Steam Frame's streamed Desktop window. |
| A flatscreen game or app in Steam Remote Play | Enable [Streaming support](#through-steams-own-streaming-streaming-support) on Steam Frame. For native input on a paired Linux PC, add [Steam Frame Companion mode](pc-linux.md#flatscreen-steam-remote-play). |
| A window streamed through Moonlight | Use the [Steam Frame keyboard with Moonlight](#through-moonlight). Companion mode only handles Steam Remote Play. |
| Steam's streamed Search field or a VR app's own keyboard request | Steam or the app handles the request. Full Keyboard on the PC can still type into a focused window that accepts desktop input. |

## Steam Frame Companion mode

With a paired Linux PC, the keyboard on Steam Frame can send text, held keys and shortcuts directly to the focused PC window during flatscreen Steam Remote Play. This lets you use the PC's [typing methods](pc-linux.md#pc-input-and-privacy) for characters that Steam's Linux client drops.

Complete [pairing and the first settings copy](pc-linux.md#sync-with-steam-frame) in SteamVR, then follow the [Remote Play setup](pc-linux.md#flatscreen-steam-remote-play). You can exit SteamVR after setup. Leave **Streaming support** on. If you close the companion, lose the connection or switch it off mid-stream, the keyboard goes back to ordinary Steam Remote Play input. You can reconnect without starting another stream.

## Through Moonlight

Install Moonlight on Steam Frame from Flathub (`com.moonlight_stream.Moonlight`) and Sunshine on the PC. Open the Moonlight window on Steam Frame, connect to the PC and use Full Keyboard as you would in a local app.

Moonlight forwards physical key presses. Full Keyboard handles other characters through Moonlight's paste shortcut.

- Letters, digits, common symbols, Enter, Backspace, arrows and shortcuts travel as keys. The PC interprets them using its own layout. The tests used US layouts on both devices. Symbols that require AltGr on Steam Frame may arrive as digits.
- For accented letters, Cyrillic, emoji and other non-ASCII text, Full Keyboard writes one character at a time to the Steam Frame clipboard and presses Moonlight's Ctrl+Alt+Shift+V shortcut. Whole words sometimes lost characters on Linux hosts. The last character remains on the clipboard. SteamOS Desktop has a separate clipboard.
- Gamescope reads new clipboard contents immediately. Full Keyboard waits for a 30 ms gap and looks for a new reader before continuing. Moonlight reads twice. Full Keyboard waits for those reads to finish before sending another character. If nobody reads it within two seconds, as in Moonlight's own menus, Full Keyboard tries physical keys. If only an unrelated reader accessed it, Full Keyboard reports that it couldn't send the character.
- Choosing a different swipe candidate sends Backspaces 20 ms apart, then the replacement word. Moonlight drops faster repeats.
- Dictation uses the same character delivery, even when **Send** is set to **Paste**.

When the keyboard has a password or PIN hint, it refuses characters that would require Moonlight's clipboard route. Direct ASCII keys still work.

Cut, Copy and Paste press Ctrl+X, Ctrl+C and Ctrl+V on the PC, so Paste pastes the PC's own clipboard. Moonlight keeps its own shortcuts, Ctrl+Alt+Shift with Q, Z, X and other letters, for itself.

The PC types pasted text itself. Sunshine on Windows types Unicode with the system's own Unicode input, which is expected to take whole words but wasn't tested. Sunshine on Linux types each character as Ctrl+Shift+U, its code and Enter, which GTK apps and Chromium-based browsers take, and which lost characters in a long paste into Firefox. Qt and KDE apps, such as Kate, show the code instead (`1f605` for 😅) unless an input method such as IBus or Fcitx5 runs on the PC. Measured in November 2026 with Moonlight 6.2 on Steam Frame and Sunshine 2026.1103 on a Linux PC, with US layouts on both.

A click with the laser reaches Moonlight as a touch, and Sunshine passes it to the PC as one. On a Linux PC with more than one display the desktop decides which display Sunshine's touchscreen belongs to, and it can pick another one than the display being streamed. A click then lands there, so the field you aimed at doesn't get the focus, while typing works once the field has it. In KDE Plasma, connect Moonlight and then give Sunshine's touchscreen the streamed display in System Settings → Touchscreen; the choice is kept. On a Windows PC clicks focused as they should. Seen in November 2026 with Sunshine 2026.1103 and KDE Plasma 6.8 on Wayland.

## Through Steam's own streaming: Streaming support

To type into a flatscreen Steam Remote Play stream, enable **Replace native keyboard** and **Streaming support** under **Settings → Integration** on Steam Frame. The [installer](installer.md) selects Yes by default. A fresh manual installation also enables Streaming support when available unless you pass `--no-defaults`. If the installed streaming library, its startup check or Steam's OpenVR library is missing, Settings explains why the switch is unavailable. You can still turn it off. With Streaming support off, Steam handles the stream's keyboard requests.

The first time you turn it on, confirm the change and restart SteamOS once so Steam loads the library. The installer offers this restart on its last page. Switching it off returns the current stream to Steam's keyboard immediately. You can turn it back on without a restart until the next SteamOS boot.

### Ordinary Steam Remote Play input

- With the stream in front, press the SteamOS keyboard button. If Full Keyboard is already open, click in the game to direct input there.
- Steam sends letters, digits and symbols as key presses in US layout positions. The PC interprets them with its active layout.
- Shortcuts, arrow keys and game controls arrive as key presses and releases. **Paste** presses Ctrl+V on the PC. For repeat, Full Keyboard releases the key before pressing it again because the streaming client ignores duplicate presses.
- Steam sends other characters, including é, Cyrillic and Japanese, as text. Windows hosts accepted Russian and whole Japanese phrases in testing. On Linux, Steam ignored these text events. The [companion](#steam-frame-companion-mode) can enter them on a supported PC. macOS hasn't been tested.

Outside a game, Steam maps the right trigger to a left mouse click. Full Keyboard keeps the SteamVR laser active while you type so a trigger pull on a key doesn't also click the PC window.

For PC VR, use the [SteamVR Desktop keyboard](pc-linux.md#launch). The headset's Streaming support setting only applies to flatscreen streams.

### Why Steam's keyboard types only Latin there

Steam's streaming client on Steam Frame is an SDL program that shows the stream through SDL's OpenVR video driver. For a character from SteamVR's keyboard that driver passes on only its first byte, as a key. The client itself and the Remote Play protocol carry any text; the PC never gets to see it. Measured in November 2026 with Steam's SDL 3.4.0 builds 1576 and 1616; SDL's own source had the same line.

### What Streaming support adds

- **A library**, `framekeyboard-stream.so` ([`stream/openvr_passthrough.c`](../stream/openvr_passthrough.c)), which the streaming client loads in place of Steam's OpenVR library. It names that library as its dependency and looks for it in its own folder, after the client's own library path, so every OpenVR call but one goes straight to Steam's, even if Steam stopped setting that path. The one it wraps hands the client's event poll through unchanged, and after each poll gives the client what Full Keyboard sent: text as SDL text events, keys as SDL key events. SDL keeps a text event's pointer, not its bytes, so the library keeps the last 32 texts and holds the next one back while 31 text events still wait in SDL's queue. Characters from Steam's own keyboard, or any other, pass as before.
- **A private socket**, `framekeyboard-stream.sock` in the user's runtime folder, between the keyboard's replacement helper and the library. It exists only while Streaming support is on: the keyboard tells the helper with every frame, and turning the setting off removes the socket and ends a stream's typing session. Only Steam's streaming client, run by the same user, is accepted; each stream has one of its own, and a newer stream's takes over. The library types a step per event pump, a frame or so apart, from a queue of 8192 entries (a tap is two, a shifted one four, a run of other text one), so a long dictation can wait there for a few seconds. When a typing session ends, such as when the panel closes, what was already sent is still typed, text and whole key presses such as a Backspace between two words; a key the session still holds down is released, and a press, or a shortcut, that has no release yet is left out. Text that lands while the panel holds a key down, such as Shift for a selection, still arrives as written: the held key comes up for the text and goes down again for the next key press that uses it. When the keyboard goes away, the library drops what is queued and releases every key it holds down. When the library hangs up, or its streaming client goes away, the typing session ends, even if the client connects again at once. A commit that does not fit the queue is dropped, with what follows it until the queue has drained. The library answers each commit by its number, counted on both sides: when it starts typing, once it is typed, or at once when it is dropped. The keyboard counts a text as delivered only then. A dropped text counts as not sent, and the keyboard says so; so does one that has not started typing two seconds after the keyboard sent it, plus the time the keys sent before it still need, which is then taken back, so it cannot arrive later, or one that started but is not typed within another second, a tenth of a second per byte and the time its plain characters take as keys, plus that same allowance. The keyboard stays on the stream either way, so Enter sends the text again once the stream types; one that had started finishes when the stream resumes, so check what arrived first. A library from an earlier release, which Steam keeps until it restarts, does not answer; its texts count once sent, as before. A key press or release that finds the queue full makes the library hang up: every key comes up, what is queued is dropped, and the typing session ends, so no Backspace, Enter or shortcut goes missing from the middle of the text.
- **A setting for Steam's start.** The client loads the library only when Steam was started with `SDL_OPENVR_LIBRARY` naming it. A drop-in for Steam's user service, `~/.config/systemd/user/steam.service.d/50-framekeyboard-stream.conf`, in the folder that service's own file names for user additions, runs the gate before each start and reads the answer it writes.
- **The gate**, `framekeyboard-stream-gate` ([`stream/stream_gate.c`](../stream/stream_gate.c)), which keeps `/run/user/<uid>/framekeyboard-stream/`:

| File | What it is |
| --- | --- |
| `steam.env` | The variable, written only when the library passed its check |
| `framekeyboard-stream.so` | A copy of the library, so removing the keyboard cannot take it from a running Steam |
| `framekeyboard-stream-check.so` | A new copy while it is checked; it takes the name above only once it passes, and one that fails stays here for Settings |
| `openvr.so` | What the variable names: a link to the copy, or to Steam's own library while Streaming support is off |
| `libopenvr_api.so` | A link to Steam's own library, which the copy depends on |
| `off` | Tells a library that is already loaded to stay idle |
| `failed` | The check at Steam's start failed; Settings then says so instead of asking for a restart |

No file of Steam or SteamOS is changed. The folder is in the runtime directory, which the system empties at shutdown.

### What keeps it from breaking streaming

- **Steam's start never depends on it.** The drop-in first removes the last answer with a system tool, then runs the gate with a five-second limit and ignores how it ends. A missing, failing or slow gate leaves Steam exactly as it comes.
- **The library is checked before every Steam start**, after a Steam update too, since Steam restarts through its service: the gate loads it in a process of its own, without any library path from the environment, and writes the variable only if it loads and binds Steam's own OpenVR library. The keyboard also checks this release's copy when it starts or reloads while the running Steam already has the variable, as after an update, so the next stream uses the installed release; a copy that fails leaves the link at Steam's own library.
- **The file Steam is told about always exists while Steam runs.** It is a link in the runtime folder. Off, uninstalled or after a failed check, it leads to Steam's own library, so a stream starts as without Full Keyboard.
- **Without the keyboard the library does nothing.** Closed or crashed, it types nothing and lets go of held keys.
- **An interface it does not know is passed through untouched.** It wraps only the overlay interface version it was written for.

What remains: the library runs inside the streaming client, so a fault in it could end a stream. It is not expected to break by itself: the risk is a SteamOS or Steam update that changes what the library relies on. If streaming stops working after one, turn Streaming support off, which takes effect with the next stream, and wait for a Full Keyboard update. `uninstall.sh` and the installer's Uninstall turn it off the same way before removing the keyboard. To remove it by hand, turn it off in Settings first, or set `"streaming_support": false` in the keyboard's config while it is closed, since the keyboard writes the drop-in again whenever it starts with the setting on; then delete the drop-in and restart SteamOS.

Measured on a Steam Frame in November 2026 with a Windows PC and a Linux PC as hosts.

## Shortcuts and macros in a stream

The [shortcut bar](shortcut-bar.md#streams-from-your-pc) uses the controls available on the device handling input. With Companion mode connected, the PC selects the profile for its focused app and runs its own **Run** buttons. A macro waits for the PC to accept each step. A rejected shortcut stops the rest of the macro.

Without the companion, Steam Frame sends key combinations through Steam Remote Play or Moonlight. The PC interprets the physical keys with its own layout. For example, a Ctrl+Z shortcut uses the Z position on a US keyboard. The headset runs its own commands and scripts locally.

In ordinary Steam Remote Play, Steam Frame identifies a streamed Steam game by its Steam app ID. Local and streamed copies use the same assignment. Other Remote Play windows share the **PC desktop stream** profile. Moonlight uses the profile assigned to Moonlight itself.

Steam Remote Play sends text and keys separately. On the ordinary streaming path, Full Keyboard allows 75 ms per key, or 140 ms for an immediate repeat, plus 150 ms before sending text that follows a key. This keeps a replacement word from overtaking the Backspaces that remove the old one. Held Backspace, Delete and navigation keys repeat every 140 ms to avoid a backlog after release. Character keys, Enter and Tab keep their 40 ms repeat interval. Moonlight uses the ordinary keyboard repeat rate.

## Steam's own keyboard route

The rest of this page records why Full Keyboard does not type into a stream the way Steam's keyboard does. It was measured on a Steam Frame in October 2026, before Streaming support, and explains why that needed its own way in.

## How Steam's keyboard reaches a streamed game

- The game runs on the PC. Libei and Gamescope input on Steam Frame never reach it.
- Its keyboard request arrives in Steam's VR keyboard status with overlay key `steamlink_openvr-overlay`, `bDispatchEventsToSteamVR` set and flags 13 (minimal, arrow keys, no Done key). Steam Link's client on Steam Frame owns that overlay and forwards keyboard events to the PC.
- For such a request, Steam's keyboard sends each key with `SteamClient.OpenVR.Keyboard.SendText`. It maps Backspace to `\b`, Enter to `\n`, Tab to `\t` and the arrows to `ESC[D`, `ESC[C`, `ESC[A`, `ESC[B`. Requests for Gamescope windows instead use `SteamClient.Input.ControllerKeyboardSendText`.
- Steam's UI exposes no other way to address the stream: `Keyboard.Show()` takes no target, and there is no public OpenVR call that sends events to another client's overlay.

## Why another keyboard cannot use that route

`SendText` can only be used through SteamVR's single keyboard session, and both states of that session break a separate keyboard. A dedicated test overlay opened Steam's keyboard for itself to measure them.

| Session | Where `SendText` text goes | Effect on Steam Frame |
| --- | --- | --- |
| Open | Only to the overlay that requested it | Correct, but any SteamVR laser click on another overlay moves the session to that overlay |
| Closed (after `Keyboard.Hide`) | To the last requesting overlay, and also as a global `VREvent_KeyboardCharInput` | Gamescope types every such event into its focused window |

- **Gamescope:** `src/Backends/OpenVRBackend.cpp` (`COpenVRBackend::ProcessVRInput`) reads keyboard character events from its global event loop. It ignores the target overlay and types the text through its always-present input method. A closed session therefore also typed the stream's text into a pinned Kate window.
- **Session moves on click:** with the session open, a laser click on our panel moved it from `steamlink_openvr-overlay` to `org.framekeyboard.panel`; the game's request then ended. The move appears to follow SteamVR's overlay input focus (Gamescope refers to a private `VREvent_OverlayInputFocusChanged`, 564). No public overlay flag prevents it.
- **Invisible Steam keyboard as a shield:** clicking Steam's own keyboard overlay, made invisible with its page ignoring clicks, also moved the session.
- **Laser passing through our panel:** clicks then landed on the theater window behind it. In those tests the session stayed, apparently because that window belongs to the same Steam Link overlay. The laser and every trigger pull then also reach the game, which is not usable.

## What another OpenVR client may do to Steam's keyboard overlay

`valve.steam.gamepadui.keyboard` has input method Mouse, `MakeOverlaysInteractiveIfVisible` set, and transform type Mountable. SteamVR draws its own frame and drag line around Mountable overlays.

From a separate OpenVR client:
- `HideOverlay` is refused with permission denied (12).
- `SetOverlayInputMethod`, `SetOverlayFlag`, `SetOverlayAlpha`, `SetOverlayWidthInMeters` and `SetOverlayTransformAbsolute` succeed.
- An absolute transform removes SteamVR's frame, and Steam makes the overlay Mountable again the next time its keyboard opens.

Whether Steam also resets alpha, width, input, flags and texel aspect on reopen was not measured. Any future use must restore them itself, including after a crash.

## What would make the library unnecessary

- **SDL:** an OpenVR driver that passes on whole characters. That would let Steam's keyboard type any text into a stream, though not shortcuts.
- **SteamVR:** a public way to send keyboard text to one overlay, or an overlay that can be clicked without taking keyboard focus.
- **Gamescope:** ignore keyboard character events addressed to other overlays (`data.keyboard.overlayHandle`). That would make the closed-session route safe.

## If this is revisited

Repeat the measurements above first, with a dedicated test overlay as the only recipient, never a real game or window. Check in this order:
1. whether a closed session still broadcasts text globally;
2. whether Gamescope still types global character events;
3. whether a laser click still moves an open session.
