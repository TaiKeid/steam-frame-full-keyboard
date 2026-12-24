# Full Keyboard for Steam Frame

<p align="center"><b>English</b> | <a href="README.ja.md">日本語</a> | <a href="README.zh-Hans.md">简体中文</a> | <a href="README.ru.md">Русский</a> | <a href="README.es.md">Español</a> | <a href="README.pt-BR.md">Português (Brasil)</a> | <a href="README.de.md">Deutsch</a> | <a href="README.fr.md">Français</a></p>

A full-size alternative to Steam Frame's built-in virtual keyboard, made for everyday use on the headset. It adds proper arrow keys, a numpad, Ctrl and Alt, and dedicated Cut, Copy and Paste keys, plus swipe typing, dictation and emoji, in 47 languages.

![Full Keyboard for Steam Frame](docs/images/keyboard-tilted.png)

## Quick install

<p align="center"><a href="https://github.com/TaiKeid/steam-frame-full-keyboard/releases/latest/download/Full_Keyboard_installer-aarch64.AppImage"><img src="docs/images/install-button.svg" alt="Download the Full Keyboard installer"></a></p>
<p align="center"><sub>This installer is for the Steam Frame, not for a PC.</sub></p>

1. Open this page in the Steam Frame's browser and download the installer with the button above.
2. Open the folder it was saved to, usually **Downloads**, and double-click the installer. The browser can't start it.
3. When asked whether to launch the file, choose yes, and when asked whether to trust it, choose yes too. This happens only the first time.
4. Follow the installer's steps.

To install from a terminal instead, see [Install manually](#install-manually).

## What it does

- Full-size layout with F1–F12, navigation keys, arrow keys, a numpad you can hide, and Shift, Ctrl and Alt keys that lock when held.
- Dedicated Cut, Copy and Paste keys that send Ctrl+X, Ctrl+C and Ctrl+V, or a terminal's own keys, such as Ctrl+Shift+C and Ctrl+Shift+V.
- Dictation: speak instead of typing, recognized on the headset or by your own Whisper speech server. Correct the text in an editor and send it, or let **Type as I speak** type each phrase straight into the app. See [dictation](#dictation).
- Swipe typing, off after a manual install and your choice in the installer, for English, German, French, Spanish, Italian, Portuguese, Polish, Dutch, Swedish, Ukrainian, Russian, Chinese Pinyin and [25 more languages](docs/configuration.md#swipe-typing), from Czech to Arabic and Hebrew. Swipe typing is powered by "FUTO Swipe" technology.
- Typing suggestions, on by default, in the languages swipe typing has: up to five completions of the word you're typing, the words you use most first.
- Japanese conversion with Mozc, with candidates as you type, and a phone-style Japanese 12-key flick keyboard.
- Pull for Shift, off after a manual install and your choice in the installer: pull a key down for its Shift character, such as ^ on the 6 key, or a capital while swipe typing is off.
- An emoji picker with Recent, drag-and-drop Favorites, categories and skin tones.
- **Stay open over apps**: the keyboard stays in place when the dashboard closes, for typing into windows floating in the world; point at a floating window to click it with SteamVR's laser.
- **Focus mode**: with native replacement, the keyboard stays up when a text field closes, ready for the next field or app, and warns when it would type into a window you cannot see.
- **Streaming support**: types into games and applications Steam streams from your PC, with shortcuts and every key, and from a Windows PC text in any language. See [streamed games](docs/streamed-games.md#through-steams-own-streaming-streaming-support).
- **Shortcut bar**: your own buttons above the keyboard, grouped into profiles. A button sends a shortcut, runs a macro of keys and waits, or starts a script or command on the headset, and a profile can show by itself whenever its app is in front. See [the shortcut bar](docs/shortcut-bar.md).
- Controller laser typing with haptic clicks and hover feedback, plus optional key sounds with six effects.
- Move it with the handle below the keyboard or by grabbing it, resize it from either bottom corner, curve it around you, pin it in place, and let auto leveling straighten it after a move.
- Dashboard following, saved placement, and relaunch-to-recenter recovery.
- Twenty-five themes, light and dark and one high-contrast, picked from previews of the keyboard, with a see-through Background option. Layouts, languages and themes are editable JSON files, chosen in a settings menu inside VR.
- Optional native keyboard replacement, start with SteamOS, and in-app updates with automatic rollback.
- An experimental integration protocol that lets alternative Steam Frame shells host the keyboard: launching, placing, styling and updating it. See [shell integration](docs/integration.md).
- English, Spanish, Simplified and Traditional Chinese, Japanese, German, French, Portuguese, Korean, Arabic, Italian, Hindi, Russian, Turkish, Indonesian, Polish, Dutch, Vietnamese, Thai, Ukrainian, Swedish, Finnish, Danish, Norwegian, Czech, Hungarian, Romanian, Greek, Slovak, Hebrew, Croatian, Slovenian, Malay, Estonian, Latvian, Lithuanian, Bulgarian, Catalan, Serbian, Persian, Filipino, Icelandic, Georgian, Armenian, Kazakh, Azerbaijani, Macedonian and Albanian, each on its standard national layout, with regional and alternative keyboards for many of them. Chinese has Simplified and Traditional Pinyin, and Traditional also has Zhuyin, Cangjie and Quick; Korean uses two-set Hangul.

![Full Keyboard swipe typing, Japanese input, dictation, emoji and Settings on Steam Frame](docs/images/full-keyboard-demo.webp)

*Swipe typing, Japanese input, dictation, the emoji picker and Settings, recorded on Steam Frame with an earlier version of Full Keyboard.*

## Installs as user, no extra steps required

- **No sudo, root access or admin password.** Full Keyboard installs into your home folder as your own user. You never need to set a password on the Frame or turn on Developer Mode.
- **One install, then updates from inside the app.** After the first install, Settings finds new versions and installs them with one button, and goes back to the previous version if a new one fails to start.
- **It just works.** Typing works as soon as it is installed, and **Replace native keyboard** needs nothing set up either: it uses a local connection SteamOS already gives Steam on every Frame.
- **Survives restarts and SteamOS updates.** With **Start with SteamOS** on, it starts hidden in the background after every boot. SteamOS updates leave your home folder alone, so the keyboard and your settings stay.
- **Not invasive.** It changes none of Steam's or SteamOS's files, system services or device permissions. Replacement hooks Steam's keyboard only while Full Keyboard runs, and if it stops, Steam's own keyboard comes back by itself. With Streaming support on, one setting in your own config folder has Steam's start load its library, after a check that leaves Steam as it comes if the library fails.
- **Memory use.** The headset loads one speech model at a time and frees it after about 60 seconds without local recognition. Japanese and Chinese conversion run only while their language is added. Turning off swipe typing unloads its model. Typing suggestions release their word list after five minutes without typing, and closing the emoji picker frees its images. The keyboard redraws only changed keys and slows to four updates a second while hidden or when you take off the headset.
- **Never reads your clipboard.** Cut, Copy and Paste only press their shortcuts, and text reaches apps as text. Full Keyboard writes to the clipboard only when you choose Paste for dictation or KDE Desktop Unicode, and to type characters beyond ASCII into Moonlight.

## Where it works

Full Keyboard is made for the **on-device experience**: the Frame dashboard, Steam's own text fields, and apps running on the Frame, including desktop apps and windows floating in the world. Focus a text field, then type with the controller laser.

**Full Keyboard can replace the native keyboard; the installer asks whether it should.** With **Replace native keyboard** on in Settings → Integration, supported keyboard requests open Full Keyboard while it is running. It needs nothing set up: it uses a local connection SteamOS already gives Steam on every Frame, and falls back to the original keyboard if that is ever unavailable. **Start with SteamOS** in the same card starts it in the background at login, hidden until summoned; the installer turns it on together with replacement. After a manual install both are off: Full Keyboard is launched by hand, and SteamOS's keyboard button opens the original keyboard. See [native replacement](docs/native-replacement.md).

Normally the keyboard lives in the dashboard: closing the dashboard hides it and releases its input, and reopening brings it back. Turn on **Stay open over apps**, beside the pin, to keep it in the world after the dashboard closes. Point either controller at a key and pull the trigger; a dot shows where each one aims. With Replace native keyboard on, a keyboard request from a window pinned in the world opens Full Keyboard there by itself.

It types into apps running on the Frame, and into PC apps and games streamed through Moonlight. With **Streaming support** on in Settings → Integration, it also types into games and applications that Steam itself streams from your PC: shortcuts and every key, and from a Windows PC text in any language. It needs Replace native keyboard and stays off until you turn it on or answer Yes in the installer, installs an additional library without changing any Steam or SteamOS file, and starts after SteamOS restarts once ([streamed games](docs/streamed-games.md)). It is **not a keyboard for VR apps streamed from a PC through Steam Link**.

Every release passes automated test suites on the development computer and on the Frame, and its features are checked in the headset across the dashboard, Steam's text fields, desktop apps and floating windows. Apps can still differ in how they take focus, non-US keymaps and input methods; see [known limitations and troubleshooting](docs/runtime.md). Feedback from fluent Japanese, Chinese and Korean users is especially welcome. Without a Steam Frame, you can try the keyboard on a Linux PC in the [desktop simulator](docs/simulator.md).

## Install manually

No AI tools, compilation, `sudo`, or SteamOS write access are needed for the release package.

1. On the **Steam Frame**, open the [GitHub Releases page](https://github.com/TaiKeid/steam-frame-full-keyboard/releases) in a browser. Download `framekeyboard-0.21.0-aarch64.tar.gz` and `SHA256SUMS` from the release assets into **Downloads**. Do not download GitHub's automatic source-code archive for this installation.
2. Open a terminal in the Frame's desktop environment and run:

   ```sh
   cd ~/Downloads
   sha256sum -c SHA256SUMS
   tar -xzf framekeyboard-0.21.0-aarch64.tar.gz
   cd framekeyboard-0.21.0-aarch64
   bash install.sh
   ```

   Continue only if the checksum reports `OK`. For a newer version, use its archive and extracted directory names.
3. Return to the Frame's dashboard and open **Full Keyboard** from the app launcher. You can also launch it from a terminal:

   ```sh
   ~/.local/bin/framekeyboard
   ```

Installing adds a desktop application entry named **Full Keyboard**. If you also want a Steam Library shortcut, use Steam's **Add a Non-Steam Game** option and select Full Keyboard. A manually created shortcut has its own name; rename an old FrameKeyboard shortcut in its Properties if needed.

Everything installs under your home directory. `install.sh` preserves settings and custom profiles, replaces the current production release, and does not enable autostart or alter Steam files. Development deployments and older unmarked release directories are preserved. Internal filenames and commands remain `framekeyboard`.

The keyboard checks for a new stable release every few hours and puts a dot on the Settings button when there is one. To update, open Settings and press **Download and install update** at the top center, or **Check for updates** there to check right now. The keyboard verifies the archive, installs it and restarts, preserving your settings. The old production release stays until the new one confirms a healthy start, then is removed. A failed start rolls back automatically. See [updates](docs/updates.md).

To uninstall, run `bash ~/.local/share/framekeyboard/current/uninstall.sh`. It stops the keyboard and its helpers, removes the app, its startup service, Streaming support's setting for Steam's start, launcher, menu entry, and the theme pictures and app names the shortcut bar found in your cache folder, and keeps your settings, your shortcut bar's profiles and the scripts in `~/.config/framekeyboard/scripts/` unless you add `--purge`, which deletes them all. Steam's keyboard is used again. See [rollback and removal](docs/runtime.md#update-rollback-and-removal). The installer's **Uninstall** does the same and asks whether to keep them.

For a manual update, quit Full Keyboard first. With native replacement enabled, use Settings → Quit Full Keyboard. Download the new release assets and repeat the installation steps. `install.sh` supports reinstalling the same version or installing an older one, and refuses while Full Keyboard is running. The installer updates, downgrades or reinstalls too, keeping your settings, and closes a running Full Keyboard first. Manual rollback means reinstalling an older release package; see [rollback and removal](docs/runtime.md#update-rollback-and-removal).

## Use the keyboard

| Action | Control |
| --- | --- |
| Type | Point at a key and press the controller trigger |
| Use a shortcut | Tap Ctrl, Alt, or Shift, then another key; or hold the modifier with one controller and press keys with the other: Ctrl, Alt and Super stay down until you let go, so Alt+Tab steps through windows |
| Super shortcuts | Tap the left Frame icon, then a key, or hold it with the other controller |
| Desktop application menu | Tap the right SteamOS icon for a native right Super press/release; the desktop controls its action |
| Clear a tapped modifier | Tap it again |
| Lock a modifier | Hold Shift, Ctrl, Alt or the left Frame icon for half a second, or tap it twice quickly; a border shows it is locked. Lock several at once; tap any locked key to unlock them all |
| Swipe a word | Turn on **Swipe typing** in the Languages and Layouts settings card, then hold the trigger and draw across the letters. Other guesses appear in the toolbar |
| Complete a word | Type its start; up to five completions appear in the toolbar. Choose one to type the rest and a space |
| Pull for Shift characters | Turn on **Pull for Shift** in the Languages and Layouts settings card, then pull a key down before letting go: 6 gives ^, and with swipe typing off k gives K |
| Cut / copy / paste | Use the Cut, Copy and Paste keys on the left; select text first when cutting or copying |
| Dictate | Press the mic key below Cut, Copy and Paste and speak. Phrases appear in an editor in place of the function keys; correct them with the keys, then press **Send** to type the text into the app. Esc stops listening |
| Type as I speak | Turn it on in the **Dictation** settings card. The mic key then listens on the normal keyboard and types each phrase into the app |
| Type emoji | Press the smiley key at the top left. Scroll the grid by dragging or with the thumbstick, choose a category above it, and release the trigger on an emoji to type it. Hold a toned emoji to choose a skin tone. Hold an emoji in Recent and drag it into Favorites to keep it. The arrow key at the top left returns to the keyboard |
| Move / rotate | Unpin, point at the line below the keyboard, hold the trigger, move your hand, then release |
| Use the headset cursor | Press AUX to show the head cursor. Aim at keys with your head and click AUX; hold AUX on the movement line to move the keyboard |
| Use grab movement | Enable **Grab to move** in the **General** settings card and apply. Point anywhere on the keyboard and hold grab/grip; the same hand's thumbstick adjusts depth |
| Prevent accidental movement | Toggle the pin icon; the keyboard still follows the dashboard |
| Keep it open without the dashboard | Toggle **Stay open over apps** beside the pin icon |
| Keep it open between text fields | With Replace native keyboard on, toggle **Focus mode**, the window icon beside Stay open over apps. The keyboard stays where it is when a field closes, types into the next field you select, and otherwise types into the app with keyboard focus; × or the keyboard button still hides it |
| Type into a game Steam streams from your PC | With **Streaming support** on, press SteamOS's keyboard button with the stream in front, or click the game while the keyboard is showing |
| Add languages to switch between | Open Settings → **Additional languages**, then tap or drag languages into the list |
| Switch between your languages | Press the language button, the last of the toolbar buttons |
| Start in the last language you chose on the toolbar (unreleased) | Turn on **Remember last language** in **Languages and Layouts**, press **Apply and save**, then switch to the language you want on the toolbar |
| Move farther / closer | While holding the movement line or grabbing, push that same controller's thumbstick up / down |
| Change size | Unpin, aim either controller's laser just outside a bottom corner of the keyboard, then hold the trigger on the corner resizer that fades in and drag. The keyboard grows or shrinks around its center |
| Curve it around you | Turn on **Curved keyboard** in the **General** settings card and apply. Unpin, aim either controller's laser just outside the left or right edge of the keyboard, then hold the trigger or grip on the handle that fades in and pull it up, toward you, or turn your hand so its laser sweeps up; push it back to flatten the keyboard. The curve stays after a restart |
| Hide the numpad | In Settings, check General → Hide numpad and Apply and save |
| See behind the keyboard | In Settings, set General → Background to Semi-transparent or Invisible and Apply and save. **Disabled** shows no case either and also lets the laser through between key groups, to click what is behind |
| Change layout, language, or theme | Open the gear icon, choose profiles, then **Apply and save** |
| Recenter | Use the recenter icon, or launch Full Keyboard again |
| Close | Use × to hide the panel in replacement mode; otherwise it exits the app |
| Quit replacement mode | Open Settings and press the exit button at the top right (Quit Full Keyboard) |

**If the keyboard has drifted out of reach, launch the app again.** When it is already running, another launch recenters the existing keyboard beneath the current dashboard instead of opening a second one. Its size is preserved. If the dashboard is closed, recentering waits until it opens.

Closing and reopening restores the last position, rotation, size and Num Lock state. Moving or tilting the dashboard carries the keyboard with it. **Auto leveling**, on by default in General, straightens a slightly crooked keyboard after you move it.

## Shortcut bar

Turn on **Shortcut bar** in Settings → **General** and apply, or answer Yes in the installer; it stays off unless you do, as the installer's question starts at No. A bar of your own buttons then sits above the keyboard; press a button to use it. The shortcut bar button in the toolbar hides the bar and shows it again.

- The tab at the bar's right end opens the **Profiles** menu: choose a profile to show it. **Manage** opens the editor, where you make profiles and their buttons.
- A button is a **Shortcut**, up to four key combinations sent in order, such as Ctrl+K then S; a **Macro**, steps of keys and waits repeated **Once**, a number of **Times** or **While held**; or **Run**, which starts a script from your scripts folder or a command on the headset.
- The button beside a profile in the menu assigns it to the app in front. The bar then shows that profile whenever the app is in front again, games Steam streams from your PC with Streaming support included; your PC's desktop and anything else streamed from it count as one app, **PC desktop stream**. The editor lists them under **Used for**.

[The shortcut bar](docs/shortcut-bar.md) covers the editor, what stops a macro, scripts and streams.

## Languages and customization

Select a language in Settings and **Apply and save**. The keyboard sends characters from that layout independently of the system keyboard layout, including Shift, Caps Lock, AltGr and dead-key accents. No matching SteamOS layout or relaunch is needed. A fresh install defaults to English; later launches use your saved selection. Add layout and language pairs under **Additional languages** to switch between them from the toolbar. See [language setup and switching](docs/languages.md).

For Japanese, pick **Romaji**, **Kana**, or **JIS** from the Language dropdown in Settings, or the **Japanese flick** layout for phone-style flick input. Romaji, Kana and Flick compose text in the keyboard and convert it to kanji with Mozc, which comes with Full Keyboard, or with the system's Anthy while Mozc is unavailable. Candidates appear as you type; Space converts; Enter commits the composition. Another Enter sends a normal Enter key. JIS mode requires an existing system IME. See [Japanese input](docs/japanese.md).

Chinese and Korean compose locally and can be selected alongside English and integrated Japanese without a system layout change. Korean uses two-set Hangul and types each syllable as the next one starts, as on a PC; 한/영 in right Alt's place switches to Latin letters. [The language guide](docs/languages.md#chinese-and-korean-composition) explains candidates, Hangul, and input limitations.

Both Pinyin methods and Traditional Zhuyin work offline from first launch. Tap ∨ to expand the first five choices to as many as 50. In Pinyin, use the arrow keys to [correct a character or word](docs/languages.md#correcting-a-character-or-word-in-either-pinyin-method) without retyping the whole phrase.

Copy a bundled JSON profile from `~/.local/share/framekeyboard/current/share/framekeyboard/` into the matching folder below, edit it, then use the **Reload config** icon in Settings:

```text
~/.config/framekeyboard/layouts/
~/.config/framekeyboard/languages/
~/.config/framekeyboard/themes/
```

Use a new profile `id` to add a choice, or the same `id` to override a bundled one. [Configuration reference](docs/configuration.md) covers fields, favorites, validation, and saved placement.

## Dictation

*These instructions cover builds with Nano support. The 0.21.0 release uses only Whisper for offline dictation.*

Choose a mode in Settings → **Dictation**, then press **Apply and save**.

- **On device** is the default. Press **Download** beside **Model** to install both speech models (588 MB). If you already have Whisper, you can keep using it or download just Nano (323 MB). The keyboard automatically uses Cohere Transcribe 2.0 Nano for [14 languages](docs/dictation.md#languages), including Japanese and Simplified Chinese. Whisper small handles Traditional Chinese and all remaining languages. It also takes over if Nano is unavailable.
- **Self-hosted** sends speech to a Whisper server you run on a computer on your network. [Speech server setup](docs/speech-server.md) covers Linux, macOS and Windows; only the Linux and macOS steps have been verified. **Test** checks the connection, and **Fall back to on device** uses the headset when the server cannot be reached.
- **Off** hides the mic key.

Dictation works in every bundled language except Japanese JIS. The mic key shows a headset for local recognition or a computer for your server. The controller ticks when listening starts and pulses when it stops.

Privacy:

- On-device audio stays on the Frame. In **Self-hosted** mode, the configured server can receive speech, queued phrases and some preceding text for context. **Test** sends silence. If the server stops responding and local fallback is enabled, the Frame handles new speech for 30 seconds. Audio captured during that interval stays local when the server returns. A bare `host:port` tries HTTPS first and can fall back to unencrypted HTTP. Use `https://` to require encryption.
- Audio and text stay in memory only. Nothing you say or type is logged or saved, apart from the Japanese phrases [learning](docs/japanese.md#learning) keeps, the conversions [Chinese learning](docs/languages.md#chinese-engines) keeps the words [typing suggestions](docs/configuration.md#typing-suggestions) count and the labels, names and commands you type into the shortcut editor, which are kept in `shortcuts.json`, never from fields marked as password, PIN or terminal, nor from terminals the keyboard recognizes.
- Steam’s own keyboard handles recognized Steam password fields. When a shell marks a field as a password or PIN, Full Keyboard accepts direct keystrokes, disables composition, suggestions and learning, and keeps typed characters off the clipboard.
- Listening stops as soon as you take the headset off or it wakes from sleep, and after 60 s of silence.
- The microphone hears everyone nearby. While a game runs, game sound may be picked up too, and a message says so while listening.

See [dictation](docs/dictation.md) for the details.

## How it works

The keyboard is a native C++20 app. Cairo/Pango draw the keys, Vulkan/OpenVR display the panel, and libei sends native controls to the Frame's local Gamescope compositor. A feature-checked Gamescope text-input protocol sends characters resolved from the selected layout, including Japanese, Chinese and Korean composition. With Streaming support, keys and text for a game Steam streams from a PC go over a private socket to a small library that Steam's streaming client loads. It does not run a browser. It goes online only to check for updates every few hours and install one when you ask, to download the on-device speech models, and to reach a speech server you set up.

Cut, Copy and Paste send shortcuts; the app never reads clipboard contents. It writes to the clipboard only when dictation's **Send** or Typing → **KDE Desktop Unicode** is set to **Paste**, and then pastes with Ctrl+V, or a terminal's own paste key, and when it types characters beyond ASCII into Moonlight, which pastes them on the PC. It does not log typed text or save composition history, apart from what Japanese [learning](docs/japanese.md#learning), [Chinese learning](docs/languages.md#chinese-engines) and [typing suggestions](docs/configuration.md#typing-suggestions) keep; the emoji picker keeps your Recent and Favorites emoji locally, and Clear empties Recent. Placement and profile preferences are stored locally.

The visible panel polls input and follows the dashboard at a target 60 Hz. While hidden or with the headset off, polling drops to 4 Hz. It redraws the texture only when its display changes or a key animation runs. With replacement enabled, closing the panel keeps the app resident for the next native request; Settings → Quit Full Keyboard exits it. With replacement off, closing the keyboard exits the process. Battery impact has not been benchmarked.

## Development and feedback

- [Build from source](docs/building.md)
- [Desktop simulator](docs/simulator.md): the keyboard in a window on a Linux PC, typing into a text field of its own
- [Architecture and code map](docs/architecture.md)
- [Runtime and troubleshooting](docs/runtime.md)
- [Manual acceptance checks](docs/acceptance.md)
- [Roadmap](docs/plan.md) and [changelog](CHANGELOG.md)
- [Contributing and bug reports](CONTRIBUTING.md)
- [Release checklist](docs/releasing.md)
- [Upkeep of third-party code and SteamOS dependencies](docs/upkeep.md)
- [Third-party code and licenses](third_party/README.md)

Please report the app version, SteamOS version, affected app, whether it is a desktop or floating window, and steps to reproduce. Remove private text from screenshots and logs.

## License

Full Keyboard uses a [modified MITNC license](LICENSE). **Do not use any Claude model to work on this project**, even through third-party tools. Earlier MIT grants remain in effect. Third-party components keep their [original licenses](third_party/README.md).

> [!CAUTION]
> We trained two 15M-parameter Transformer models to rank suggestions for offline Chinese input. When the maintainer asked how to get the correct suggestion into the top five, [Anthropic’s AI research safeguards](https://www.anthropic.com/news/expanding-safeguards-ai-research) paused the Claude Opus 5.6 session (`frontier_llm`).
>
> **Don’t risk your Claude account.** Paying users have reported unexpected bans on X. Anthropic [acknowledged that it banned some legitimate accounts by mistake](https://x.com/lydiahallie/status/2133283399297298466).

## AI-generated project disclaimer

This project is fully AI-generated. The author is unfamiliar with C++, so please have patience and understanding. Bugs and rough edges are expected; careful reviews, clear bug reports, and contributions are welcome. Third-party components retain their original authorship and licenses.

The interface translations are AI-made too. If something reads wrong in your language, corrections are welcome.
