# Desktop simulator

The simulator runs Full Keyboard in a window on a Linux PC, typing into a text field above it. It is for trying the keyboard without a Steam Frame: for native speakers checking Chinese, Japanese and Korean input, and for AI agents that drive it through computer use. It runs the keyboard's own code, the same as on the headset, but everything it types stays in its own field. The on-screen keyboard uses a private clipboard; the sequence editor below it supports explicit desktop Copy, Cut and Paste. A shortcut bar Run button made in it starts a real program on the PC, as on the headset. Only learning keeps typed words on disk, in the simulator's own settings folder: Japanese and Chinese conversions and typing suggestions' words.

The simulator runs on Linux x86-64. To type into other applications with a headset, use the separate [SteamVR PC app](pc-linux.md).

## Build and run

The dependencies are those of a [host build](building.md#dependencies), apart from SteamVR and Vulkan, which the simulator does not need. Its own preset builds only the simulator:

```sh
cmake --preset simulator
cmake --build --preset simulator
./build/simulator/framekeyboard-simulator --layout ja-flick-12 --language ja-flick
```

In a development build, `cmake --build build/host --target framekeyboard-simulator` builds it beside the other programs, as `build/host/framekeyboard-simulator`. An [AppImage](#appimage) runs it without building anything.

The window shows the text field at the top and the keyboard below it. The keyboard's × shows, so the toolbar lays out as on the headset, but it closes nothing; close the window to quit. Below the keyboard are three buttons of the simulator's own: **App**, **Slow field** and **Clear field**. Click in the top field to move its caret. The PC's own keyboard edits only the focused sequence editor at the bottom; it never types directly into the top field.

![The simulator converting にほんご, with 日本語 already typed into its field](images/simulator.png)

### Testing dictation in a development build

Set `FRAMEKEYBOARD_WHISPER_HOST` and `FRAMEKEYBOARD_COHERE_HOST` as described in [build dependencies](building.md#dependencies) before configuring the simulator. Its build preset targets only the simulator itself. Build the two recognizers in the same directory before launching it.

```sh
cmake --preset simulator
cmake --build build/simulator --target framekeyboard-simulator whisper_engine cohere_engine
./build/simulator/framekeyboard-simulator
```

The helper uses Python 3 and records through PipeWire's `pw-record`. In **Settings → Dictation**, **Download** installs the [speech models](dictation.md#on-device-recognition) in the simulator's own data directory. The simulator uses the PC's microphone. Test with non-sensitive speech.

## Pointers

| Input | Acts as |
| --- | --- |
| Left mouse button | A laser and its trigger: point, press, and drag to flick or swipe. The scroll wheel scrolls the candidates, the emoji grid and Settings |
| Right click | A second laser that stays pressed where you clicked, until the next right click releases it. Hold Shift, Ctrl or a key with it, and press keys with the left button |
| Touch screen | Each finger is a laser of its own, for two-handed typing |

Moving off the keyboard is the laser leaving the panel: a key still held is let go without typing, except a repeating key such as Backspace, which repeats until the button is released. A click outside the keyboard, in the field or on the simulator's buttons, is a laser click elsewhere: it ends ↶'s chance to reopen the phrase just typed, as on the headset; moving over the field with the button up keeps it, as a laser resting off the keys does. Leaving the window altogether does not, since nothing outside it reaches the field, and neither does a move outside the window, or onto its edge, with the button up, as a pointer-driving tool parks the mouse after each click. When another window takes the focus while the button is held, the press is let go unless the pointer comes back into the window or releases within half a second; a motion far outside the window that some desktops send with the focus change is ignored meanwhile, so a flick or swipe in progress carries on. **Clear field** also cancels the keyboard's open reading, so the next word starts anew.

With `FRAMEKEYBOARD_SIMULATOR_TRACE=1` set, the simulator writes the window's pointer events to stderr: presses, releases and moves with their positions, window events by SDL number, and when ↶'s chance to reopen a phrase opens or ends, after which event. It shows what a pointer-driving tool really sends. Nothing typed is written.

## Replay a physical key sequence

Click the editor below **App**, **Slow field** and **Clear field**, then type or press desktop **Ctrl+V** to paste a sequence. Click **Type**, or press **Enter** while the editor has focus. The sequence presses the on-screen keys at 280–360 ms intervals, with a short pause every 12 keys and roughly 45 ms holds. It appends to the current composition through the simulator's normal pointer press/release path. It adds no commit key and does not clear the field or reading. After replay, inspect the candidates and commit normally.

The notation names physical US key positions, independent of the active language's legends: `a` presses `KeyA`, `6` presses `Digit6`, and `/` presses `Slash`. Uppercase letters and shifted US punctuation hold Shift for that key. The active language still decides what those keys mean. Use a full keyboard with the required physical keys and close menus before replay. A missing key or unsupported character rejects the entire sequence before any press.

Actual spaces and the visible marker `␣` both press **Space**, including at the end. They are never trimmed. This matters for Zhuyin's first tone; digits and punctuation are its physical phonetic/tone keys too. For example, `su3cl3` types the Zhuyin reading of 你好, and `w;␣` ends ㄊㄤ with a first-tone Space. Pinyin can use `nihao`. A Space supplied in a Pinyin sequence retains its usual selection/commit behavior; replay sends no extra Space or Enter.

An explicit desktop paste removes one terminal LF or CRLF, as a code block's Copy button may add one, while preserving every space or `␣` before it. Internal line breaks remain and are rejected. The editor shows real spaces, supports click-to-place, arrows, Home/End, Shift selection, Ctrl+A, Backspace/Delete and Ctrl+Backspace/Delete. Desktop Ctrl+C/X/V operate on this editor only while it has focus. Its text stays in memory and is not saved with settings.

**Cancel** or **Esc** stops replay and releases its held keys without erasing the partial composition. Editing the sequence, clicking another control/key, changing the layout/language or losing window focus also stops it. **Clear field** still clears the reading and output. Slow field works during replay, as for manual clicks.

## Options

| Option | Effect |
| --- | --- |
| `--layout ID` | Start with this layout. Without `--language`, use the main language |
| `--language ID` | Start with this language. Without `--layout`, keep the main layout if compatible or choose one that can type the language |
| `--theme ID` | Start with this theme |
| `--list` | List the layout, language and theme IDs |
| `--slow-field` | Start with the slow field on |
| `--debug` | Accepted; [debug mode](building.md#debug-mode) is always on in the simulator |
| `--anthy-dictionary FILE` | Use this Anthy dictionary; see [Japanese](#japanese) |
| `--config-dir PATH` | Keep settings here instead |
| `--data-dir PATH` | Read extra profiles from here |
| `--duration SECONDS` | Quit after this time |
| `--japanese-candidates` | Print what Japanese input offers for phrases read from standard input, without a window; see [Japanese candidates](#japanese-candidates) |
| `--chinese-candidates` | Print the conversion and candidates of Pinyin or Zhuyin readings read from standard input, without a window; see [Chinese candidates](#chinese-candidates) |
| `--chinese-method ID` | With `--chinese-candidates`, type the readings with this input method only, such as `chinese-zhuyin`; give it again for more |
| `--candidates N` | How many candidates it lists for each phrase and segment, 12 live and 6 a segment by default, 12 for each Chinese reading |
| `--mozc-server PATH` | With `--japanese-candidates`, convert with this `mozc_server` rather than the bundled one, Anthy only while it can't answer |
| `--anthy-only` | With `--japanese-candidates`, convert with Anthy alone, to compare it with Mozc |
| `--no-word-forms` | With `--japanese-candidates`, leave out the usual forms of words within segments, to compare |

A chosen layout or language sets the main keyboard for the next launch. A theme by itself preserves the main keyboard and any [remembered toolbar choice](configuration.md#additional-languages). Settings, the emoji picker and the language button are the keyboard's own, as on the headset. The simulator keeps its settings in `~/.config/framekeyboard-simulator` (`$XDG_CONFIG_HOME/framekeyboard-simulator`), and refuses to use an installed keyboard's `~/.config/framekeyboard`. Custom profiles go in its `layouts`, `languages` and `themes` subfolders, as described in the [configuration reference](configuration.md).

## Slow field

Steam's own text fields confirm each key the keyboard sends before taking the next one, which takes a moment. The slow field does the same: it answers every key press and every piece of text "waiting" for about 30 ms before taking it, and the keyboard holds the rest back meanwhile, as it does on the headset. Use it to check how typing and ↶ behave in Steam's fields. Turn it on with `--slow-field` or the **Slow field** button.

## App

The **App** button stands for another app taking the keys, so the [shortcut bar](shortcut-bar-design.md) can be tried with profiles assigned to apps. Each click goes on to the next of Notes, Terminal (both apps in SteamOS's Desktop), Game (a Steam game), Moonlight, Game streamed from a PC (a Steam game streamed from a PC), PC desktop stream (a stream from a PC that names no Steam game, which all count as one app) and Steam, then round again; it starts on Notes. Each is another window with an identity and a name of the simulator's own; Steam is Steam's dashboard, which can't be assigned and takes no typing, as on the headset. Nothing of the computer's own apps is read.

## Japanese

Kanji conversion uses [Mozc](japanese.md#mozc) where the build has its server (`FRAMEKEYBOARD_MOZC_HOST`, [building](building.md)), keeping its profile in the simulator's config folder, and Anthy otherwise, as on the headset. Unlike the headset, which converts with Anthy at once while Mozc isn't answering, the simulator waits up to 3 seconds for Mozc, started again if it went, so a test sees what Mozc offers. Candidates Anthy converted anyway have an orange border (Settings → Debug → **Mark Anthy suggestions**). Anthy is the library `libanthy.so.0` and its dictionary. Install your distribution's Anthy package, or point the simulator at an Anthy unpacked somewhere else:

```sh
A=/path/to/unpacked/anthy
LD_LIBRARY_PATH=$A/usr/lib ./build/simulator/framekeyboard-simulator \
  --anthy-dictionary $A/usr/share/anthy/anthy.dic --layout ja-flick-12 --language ja-flick
```

`FRAMEKEYBOARD_ANTHY_DICTIONARY=FILE` does the same as `--anthy-dictionary`. The dictionary must match the library's version. Without Mozc or Anthy the keyboard still composes kana, and says "Japanese conversion needs the Anthy library" when you convert. As on the headset, Anthy always learns ([Japanese learning](japanese.md#learning)), but the simulator keeps what it learns in `.anthy` inside its own config folder, not in your home, so it neither copies nor touches your desktop's input method's learning. The JIS language relies on a system input method and cannot type in the simulator.

### Japanese candidates

`--japanese-candidates` checks conversion much faster than typing in the window. It reads phrases from standard input, one a line, types each as the keyboard would, and prints its live candidates and what 変換 converts it to, segment by segment, each candidate separated by `|`. A line with Latin letters is typed as romaji, so `konnichiha` reads こんいちは, as on the keyboard. Any other line is typed as kana, as the flick and JIS kana layouts do, and spaces are left out. Empty lines and lines starting with `#` are copied as they are, for notes. It uses the same Mozc, Anthy, phrase lists and emoji as the keyboard, with learning off, so every run offers what a new profile does, and leaves no learned history. Mozc gets a fresh temporary profile on every run; its server stops before that folder is removed, including if reporting fails. Anthy uses an anonymous personality, keeping only its lock file in the simulator's settings folder. Each line says which engine converted it: `(Mozc)`, or `(Anthy)` with `--anthy-only`, without a Mozc server, or where Mozc didn't answer within 3 seconds.

```sh
printf 'じかんがあう\nkyouhaiitenkidane\n' | ./Full_Keyboard_simulator-*.AppImage --japanese-candidates
```

```text
じかんがあう
  live (Mozc)  時間が合う | 時間が | 次官が | …
  変換 (Mozc)  [時間が | 次官が | …] [合う | 会う | あう | …]
kyouhaiitenkidane → きょうはいいてんきだね
  live (Mozc)  今日はいい天気だね | …
  変換 (Mozc)  [今日はいい天気だね | …]
```

### Chinese candidates

`--chinese-candidates` does the same for Chinese: it reads readings from standard input, one a line, and prints, for each input method, the conversion and the candidates for its start. Each output line names the engine. A line in Zhuyin symbols is typed on the standard Zhuyin keys. A space gives a syllable written without a tone mark the first tone, as one left open at the end gets; after a tone mark it only separates. A Latin line is typed as Pinyin, Simplified and Traditional, without its spaces and tone digits; with `--chinese-method chinese-zhuyin` it is the Zhuyin keys themselves instead, and with `chinese-cangjie` or `chinese-quick` those methods' keys. The phonetic methods use the two model packs bundled with the keyboard. The report writes no settings and learns nothing.

```sh
printf 'nihao\nㄋㄧˇ ㄏㄠˇ\n' | ./Full_Keyboard_simulator-*.AppImage --chinese-candidates --candidates 5
```

For Pinyin and Zhuyin, a report requesting more than five choices expands the active reading. For example, to check the full list without typing into another application, run the following from the repository root.

```sh
printf 'shi\n' | ./build/host/framekeyboard-simulator --chinese-candidates --candidates 50
```

For a developer comparison, start the simulator with
`FRAMEKEYBOARD_PINYIN_SEARCH=reference` to use the full-width FP32 reference
decoder for Simplified Pinyin. Its default uses the same weights with native
Q8 inference and a narrower search. Traditional Pinyin has an independent
`FRAMEKEYBOARD_TRADITIONAL_PINYIN_SEARCH=reference` override for its full-width
floating-point search; its default uses a separate native-Q8 TP instance.
Candidate order can differ between search modes. Neither TP setting changes
Zhuyin's independent instance. Zhuyin defaults to native-Q8 inference with
128 partial conversions, a 12-natural-log-unit cutoff and one reusable beam
within 32 MiB. If the newest checkpoint cannot fit, it keeps the last fitting
one. Reuse still requires the exact syllable prefix and context; otherwise it
recomputes. `FRAMEKEYBOARD_ZHUYIN_SEARCH=reference`
selects its full-width floating-point reference decoder without changing either
Pinyin method.

In both native and reference modes, clearing Chinese history refreshes the
current reading without requiring you to retype it. Manual vocabulary entries
remain available.

#### Experimental table context

`FRAMEKEYBOARD_TABLE_CONTEXT_COUNTS=/path/to/context-counts.bin` enables the
default-off contextual Quick/Cangjie experiment. The external file contains
sorted little-endian records of four unsigned 32-bit values: three Unicode
code points and a positive public-corpus count. A zero first code point marks
a bigram. Duplicate, unsorted, invalid or oversized data falls back to native
ordering. Data is not included in the AppImage; the experiment uses the same
pinned [CC BY 4.0 source](../third_party/chinese-ranks/README.md) as the ranks.
Keep the counts file fixed while the process runs; restart after changing it.

The frozen ranking weights are eight for Quick and four for Cangjie, with a
half-weight trigram only after two prior characters. Quick's first choice and
Cangjie's common exact matches stay ahead of reordered alternatives. Offered
characters remain selectable.

Context comes from acknowledged output, including Quick's automatic front
sending. Admission alone is insufficient. Acknowledgements affect the next
normal code lookup, never a menu beneath a press. Observed caret/native edits,
field/window/profile changes, sensitive fields, cancellation and uncertain
delivery clear future context. Already-presented choices remain fixed until
normal reading mutation; actual target/profile resets retain their existing
composition-discard policy. New lookups for unknown direct targets use native ordering. The
simulator identifies its own single private receiver; clicking its field or
Clear field invalidates context. No field or system clipboard text is read,
and no personal context file is written. Out-of-band edits without an existing
input/focus/pointer signal cannot be inferred.

## AppImage

The simulator AppImage runs without installation. It includes the simulator, its libraries, both [offline Chinese model packs](building.md#offline-chinese-models) and the words and kaomoji for Japanese completion. Optional components include Mozc, swipe typing, Anthy and its dictionary, the emoji dictionary and the Cangjie and Quick tables.

```sh
chmod +x Full_Keyboard_simulator-0.22.1-x86_64.AppImage
./Full_Keyboard_simulator-0.22.1-x86_64.AppImage --layout ja-flick-12 --language ja-flick
```

It takes the same options as the simulator and keeps its settings in the same folder. Without FUSE, add `--appimage-extract-and-run`. The bundled libraries need a compatible CPU and C and C++ runtime libraries at least as new as those on the build system. The build prints the glibc version it needs. Swipe typing and Mozc depend on the engines included at build time. The standard `scripts/simulator-appimage.sh` package omits the dictation helper and speech engines.

`scripts/simulator-appimage.sh` builds it into `out/simulator/`, with a `SHA256SUMS` file. It builds the `simulator` preset, copies the simulator and its composition engines into an AppDir, and bundles every library they load apart from the system's own C and C++ runtimes, graphics drivers and display, sound and system-service connections. `libstdc++` and `libgcc_s` stay on the host: child programs such as bubblewrap, Mozc and Python inherit the AppImage's library path, and bundling older runtimes could mask the versions they or graphics plugins need. The glibc scan includes Mozc's server as well as the simulator and modules. `usr/share/licenses/BUNDLED.txt` inside it lists each bundled library's package, version and license, beside the packages' license files. It needs:

| Variable | What |
| --- | --- |
| `FRAMEKEYBOARD_APPIMAGETOOL` | appimagetool. 1.9.1 from [AppImage/appimagetool](https://github.com/AppImage/appimagetool/releases/tag/1.9.1), `appimagetool-x86_64.AppImage`, SHA-256 `ed4ce84f0d9caff66f50bcca6ff6f35aae54ce8135408b3fa33abfc3cb384eb0`, works; its extracted `AppRun` needs no FUSE |
| `FRAMEKEYBOARD_APPIMAGE_RUNTIME` | The type2 runtime put in front of the image. 20251108 from [AppImage/type2-runtime](https://github.com/AppImage/type2-runtime/releases/tag/20251108), `runtime-x86_64`, SHA-256 `2fca8b443c92510f1483a883f60061ad09b46b978b2631c807cd873a47ec260d` |
| `FRAMEKEYBOARD_ANTHY_ROOT` | Optional: an unpacked Anthy package, with `usr/lib/libanthy.so.0` and `usr/share/anthy/anthy.dic`, to bundle. The AppImage then converts Japanese with it unless `FRAMEKEYBOARD_ANTHY_DICTIONARY` names another dictionary |
| `FRAMEKEYBOARD_IBUS_ROOT` | Optional: unpacked `libibus` and `ibus` packages, with `usr/lib/libibus-1.0.so.5` and `usr/share/ibus/dicts/emoji-ja.dict`, to bundle for Japanese emoji candidates, which the Steam Frame has of its own. `FRAMEKEYBOARD_EMOJI_DICTIONARY` names another dictionary at run time |
| `FRAMEKEYBOARD_IBUS_TABLE_ROOT` | Optional: an unpacked `ibus-table-chinese` package, with `usr/share/ibus-table/tables/cangjie5.db` and `quick5.db`, to bundle for Cangjie and Quick, which the Steam Frame has of its own. `FRAMEKEYBOARD_TABLE_DIRECTORY` names another folder of tables at run time |
| `FRAMEKEYBOARD_EXECUTORCH_HOST` | Optional: includes swipe typing, as for a [host build](building.md#dependencies) |
| `FRAMEKEYBOARD_MOZC_HOST` | Optional: includes Mozc's server, so Japanese converts with Mozc, as for a [host build](building.md#dependencies); without it, Anthy converts alone |
| `FRAMEKEYBOARD_MODEL_PACK_DIR` | Both pinned 15M Chinese archives. Set `FRAMEKEYBOARD_WHISPER_HOST` to the host prefix containing the pinned CPU GGML library ([building](building.md#dependencies)). |

The optional Anthy, IBus and Chinese-table roots must match the pinned package
payloads in `scripts/simulator-appimage/{anthy,ibus,ibus-table-chinese}.sha256`.
Those files record the package versions and archive hashes as well as each
bundled file's hash. Packaging verifies the bytes before building; an incomplete,
modified or different-version root is rejected. See [upkeep](upkeep.md) before
changing a pin.

Download the tool and the runtime outside the source tree, check their SHA-256, and extract appimagetool with `--appimage-extract` or `unsquashfs`. A bundled Anthy is LGPL 2.1 and its dictionary GPL 2, and many bundled libraries are LGPL: whoever passes the AppImage on must also offer their sources. [Anthy's notes](../third_party/anthy/README.md) say where its source is; the others are the sources of the package versions in `BUNDLED.txt`.

## Korean and Chinese

Two-set Hangul (`ko-kr`) needs libhangul when building: the build makes its engine when pkg-config finds `libhangul`, and without it choosing two-set Korean says the Hangul engine is unavailable. Chinese Pinyin and Zhuyin need the pinned Chinese engine prefix described above. After providing the dependency, configure and build again. Cangjie and Quick need no build support, but read SQLite (`libsqlite3.so.0`) tables installed by ibus-table in `/usr/share/ibus-table/tables` ([languages](languages.md#chinese-and-korean-composition)); `FRAMEKEYBOARD_TABLE_DIRECTORY` names another folder holding `cangjie5.db` and `quick5.db`, such as an unpacked `ibus-table-chinese` package's, and the AppImage brings its own.

## What it does not simulate

- **VR placement.** Moving, resizing and auto leveling are off. Pin, Recenter, Stay open over apps and Focus mode still show in the toolbar but have nothing to act on.
- **Haptics and haptic sounds.**
- **Steam.** Native keyboard replacement, Start with SteamOS, Streaming support and updates have no effect here; Streaming support can be ticked to read its questions, but nothing is installed. The field is not one of Steam's; the slow field only imitates their timing.
- **Headset audio.** A [development build with dictation](#testing-dictation-in-a-development-build) can use local speech models or a speech server. The PC cannot reproduce the Frame's microphone filters, headset removal or VR workload.
- **Swipe typing**, unless the build includes the swipe engine ([building](building.md#dependencies)); without it, Settings keeps swipe typing off.
- **A full text editor.** The field has no undo or rich text, and ↑ and ↓ move between lines separated by line breaks, not wrapped lines.

## Privacy

- The receiver and sequence editor's text stay in the window's memory. They are never logged or saved, and closing the window discards them. Japanese and Chinese learning and typing suggestions keep what they learn from keyboard input, as on the headset.
- The on-screen Cut, Copy and Paste send Ctrl+X, Ctrl+C and Ctrl+V to the receiver, which uses a clipboard of its own; dictation's paste Send also writes that private clipboard. Only an explicit desktop Ctrl+V in the focused bottom sequence editor reads the system clipboard. Desktop Ctrl+C/X there copy its selected text to the system clipboard. The simulator does not poll the clipboard or read it for debugging.
- Settings, additional languages, what Japanese, Chinese and typing suggestions learned, and emoji Recent and Favorites are saved in the simulator's settings folder, as on the headset. Dictation models, if downloaded, go to `~/.local/share/framekeyboard-simulator/models`.

## For AI agents

To check many Japanese or Chinese readings, use [`--japanese-candidates`](#japanese-candidates) or [`--chinese-candidates`](#chinese-candidates) rather than typing each in the window, and keep the window for presses, flicks, swipes, timing, learning and what the keyboard looks like. Everything works with a mouse: click to press, drag to flick or swipe, right click to hold a second pointer. The caret does not blink, so every screenshot shows it. The window keeps the keyboard's proportions (1600 by 1000) at whatever size it is given. `--slow-field` reproduces Steam's delivery timing.

### Driving the window with cua-driver

[cua-driver](https://github.com/trycua/cua) presses, drags and takes screenshots in another program's window through calls an agent can make from a shell. On a Wayland desktop it reaches only X11 windows, and SDL ignores its clicks while XInput2 is on, so start the simulator under X11 with XInput2 off. Give each run a new settings folder and home, so that learning and conversion profiles stay out of anyone's own, and choose the layout or language to test:

```sh
cua-driver serve --no-overlay &
run=$(mktemp -d); mkdir "$run/home"
HOME=$run/home SDL_VIDEODRIVER=x11 SDL_VIDEO_X11_XINPUT2=0 FRAMEKEYBOARD_SIMULATOR_TRACE=1 \
    ./Full_Keyboard_simulator-*.AppImage --config-dir "$run/config" --language de-de 2> "$run/trace.log" &
```

`--list` shows the layout and language IDs. Then find the window and work in it, each call naming its process, window and a session label:

```sh
cua-driver call list_windows '{}'    # the window titled "Full Keyboard simulator": its pid and window_id
w='"session":"run1","pid":PID,"window_id":WID'
cua-driver call get_window_state "{$w,\"include_accessibility_tree\":false}" --screenshot-out-file shot.png
cua-driver call mouse_button_down "{$w,\"x\":499,\"y\":426}"
cua-driver call mouse_button_up "{$w,\"x\":499,\"y\":426}"
```

- **Press** with `mouse_button_down` and `mouse_button_up` at the same point. **Flick or swipe** with `mouse_button_down`, a few `mouse_drag` steps along the way, then `mouse_button_up` where it ends. **Hold a second pointer** with `mouse_button_down` given `"button":"right"`, then `mouse_button_up`; do the same again to let go. `mouse_button_up` takes no `button`: it releases whatever is held, and one given a `button` is refused and leaves the button down.
- Never use cua-driver's `drag` tool: it creates a virtual pointer device that the desktop treats as a real mouse, outside the window. `click` works but is slow.
- Coordinates are pixels of the screenshot, whatever the window's size. Take a screenshot and measure the keys from it before pressing, and again after changing layout, page or window size.
- Call `get_window_state` once with a new session label before the first press of a run; labels end between runs.
- If another simulator window is open, take the newest process and leave the others alone.
- Take a screenshot of the state before each action under test, and repeat anything odd before reporting it. Presses can be lost while someone else uses the computer; `trace.log` shows which presses and releases arrived.
- While the screen is asleep, screenshots fail but presses still land.
- Conversion engines answer within milliseconds on a desktop, so a late answer is hard to provoke. Report such races as not reached rather than passed.
- Close your window by its process ID. `pkill -f` with a pattern also matches the shell that runs it.

## Code and tests

The simulator lives in `src/simulator/`; its AppImage's launcher, desktop entry and icon in `scripts/simulator-appimage/`. `field.cpp` is the text field and the sink that takes the keyboard's output; `simulator.cpp` draws the window's contents and routes pointers to `App`, using only Cairo and Pango; `platform_linux.cpp` finds its folders and points Anthy at a dictionary; `main.cpp` is the SDL window. A Windows port needs its own `platform` file and a `keyboard_core` that builds there.

The `simulator` CTest checks the field's editing keys, caret and clipboard, the slow field's confirmations, and the keyboard typing through the simulator: flick, Enter, ↶ in normal and slow fields, English with a held Shift, Copy and Paste, and leaving the keyboard. It also checks physical sequence parsing, trailing spaces, paste line endings, editor replacement, paced replay through the keyboard, modifier release and cancellation, and the shortcut bar: its editor, profiles following the App button, and a Run button, which starts a real command that writes a marker in the test's own temporary folder. `build/host/simulator-tour DIR` renders the window in a few typed states to PNG files for review, with real candidates when Anthy is set up as above.

The picture at the top of this page is the tour's `05b-converting-after-text.png`, scaled to 75% and cut below the window's buttons:

```sh
A=/path/to/unpacked/anthy
tour=$(mktemp -d)
LD_LIBRARY_PATH=$A/usr/lib FRAMEKEYBOARD_ANTHY_DICTIONARY=$A/usr/share/anthy/anthy.dic \
    ./build/host/simulator-tour "$tour"
magick "$tour/05b-converting-after-text.png" -resize 75% -crop 1200x668+0+0 +repage -strip \
    docs/images/simulator.png
rm -r "$tour"
```
