# Shortcut bar

The shortcut bar puts your own buttons above the keyboard. A button can send a shortcut, play a sequence of keys and waits, or run a command or script. Group buttons into profiles, then pick a profile by hand or assign it to an app.

## Turning it on

Turn on **Shortcut bar** in Settings → **General**, under Hide numpad, and press ✓, or answer Yes on its page in the [installer](installer.md), which starts at No and shows only when the installer sets up a first install. While you have no profiles, the bar first shows two empty slots, so its menu, and through it the editor, can be reached.

A shortcut bar button joins the toolbar, after Pull for Shift. It hides the bar, and the bar stays hidden everywhere until you press the button again; its icon is crossed out while nothing shows. Pressed while nothing shows, it brings back the profile for the app in front, or an empty bar if there is none, so the menu can be reached.

The bar hides in Settings and in dictation mode, and stays up with the emoji picker. A shell that hosts the keyboard has no shortcut bar.

## Profiles and the menu

The tab at the bar's right end opens the **Profiles** menu:

- Press a profile's name to show it on the bar. It shows until another app comes to the front.
- The button at the right of each row assigns that profile to the app in front, and lights up: from then on the bar shows that profile whenever this app is in front. Press a lit button to remove the assignment. An app has at most one profile; a profile can be assigned to several apps, and up to 128 apps can have one.
- **Manage** opens the editor on the profile showing.

The tooltip of an assign button names the profile and the app. When the button is dimmed, its tooltip says why: Steam's dashboard or one of Steam's own windows or text fields is in front, or the keyboard can't tell which app is.

A bar with more buttons than fit scrolls sideways, with the stick while the laser is on it, or by pressing it and dragging. Each profile keeps its scroll position while the keyboard runs.

### Which profile shows

Each time another app comes to the front:

1. The app has a profile: that profile shows.
2. Otherwise, the profile you picked last in the menu for an app without one, as long as no app is assigned to it. If every profile you picked is assigned to an app, the one picked last shows all the same.
3. Otherwise, if you never picked one, no bar shows. The toolbar button then shows the bar as crossed out, but a later app with a profile brings the bar back by itself.

Choosing a profile while an app with its own profile is in front shows it only until the app changes. Saving in the editor shows the profile you had selected there, as if you had picked it.

### What counts as one app

Steam Frame uses the following rules when it handles input. In [SteamVR Desktop or Companion mode](#streams-from-your-pc), the PC uses the focused app reported by KWin. Each PC keeps its own assignments.

| In front | One app is |
| --- | --- |
| A Steam game, or a non-Steam shortcut, on the headset | The game, by its Steam ID. The same game streamed from your PC with Streaming support is the same app, so one assignment covers both |
| Any other program on the headset | The program's file |
| An app in SteamOS's Desktop | The app, as its window manager names it |
| A game streamed from your PC with Streaming support | The game, by its Steam ID, also when it isn't installed on the headset |
| Your PC's desktop, or anything streamed from it that isn't a Steam game | **PC desktop stream**: all of these are one app, since which program the PC has in front can't be seen |
| Moonlight | Moonlight itself: the app on the PC can't be seen |

Steam's dashboard and Steam's own windows and text fields are never apps that can have a profile. With the uinput backend the keyboard can't tell apps apart: only profiles you pick by hand show.

## Buttons

Buttons look and act like keys: they light up under the laser and press with the trigger, and act when you let go over the same button.

| Kind | What a press does |
| --- | --- |
| **Shortcut** | Sends one to four key combinations in order, such as Ctrl+K, then S |
| **Macro** | Runs up to 32 steps in order: **Keys**, one or more key combinations recorded in a row, and **Wait**, 0.1 to 10 seconds. It presses keys; it never types text |
| **Run** | Starts a script or command on the device where you created the button |

A Run button has a small `>_` mark in its top right corner, so it is told apart from buttons that press keys.

Only the keys you recorded are sent: a Shift you tapped on the keyboard first is not added to them, and a modifier you hold or locked is let up for the shortcut. A reading or word still being composed goes to the app first. In Pinyin and Zhuyin, a key shortcut or macro finishes the other hand’s held tap before acting. A held number picks the displayed choice and a final letter joins the reading. A pull keeps its shifted symbol. When you hold a candidate directly, the shortcut waits for you to release it on that choice. Dragging off or canceling the candidate cancels the waiting shortcut too.

A button whose keys can't be sent where the keyboard types is dimmed, as Cut is in a terminal: in Steam's own text fields, which take only a few keys. While Steam's dashboard has the keys, a button stays lit and a press does what a key press does there: Focus mode's icon shakes, or a line asks you to click the window first. Run buttons are never dimmed for that. A button with nothing to send or start yet is dimmed too.

### Repeat

A macro's **Repeat** is **Once**, a number of **Times** (2 to 99), or **While held**. A While held macro starts as you press it and runs pass after pass until you let go; the pass under way finishes. A quick press on it while that last pass finishes takes the hold again.

A running button stays lit. A run planned to take longer than half a second also shows its progress: a stroke that runs clockwise around the button's border from the top, once over the whole run, or once per pass for While held.

### What stops a run

A run stops, sending nothing more, when:

- you press its button again, or anything else on the keyboard or the bar: a key, another button, the menu's tab, a row or an assign button;
- another window comes to the front, a dialog of the same app included, or where the keyboard types goes away; in a stream from your PC, when that stream ends or another begins, the dashboard opens over it, or Stay open over apps ends;
- the keyboard hides, Settings or dictation mode opens, or the headset sleeps;
- a step can't be delivered.

A While held button you are still holding is the exception to the first rule: its own press takes the hold again rather than stopping it.

## The editor

**Manage** in the menu opens the editor, a screen of its own with ← and ✓ at its top left. It fills the keyboard's case, with the numpad or without it.

- **Profiles**, at the left: press one to select it, drag to reorder. The selected profile's row has rename and delete; deleting a profile that has buttons asks first. **New profile** adds one. **Used for** lists the apps the profile is assigned to, each with ✕ to remove it.
- The strip at the top shows the selected profile's buttons as they look on the bar, then **+**. Press a button to edit it; drag it sideways to reorder, drop it outside the strip to delete it, or drop it on another profile's row and choose **Move** or **Copy**.
- **Label** is the button's text, two lines and 24 characters at most. **Action** is Shortcut, Macro or Run.
- Shortcut: **Record** records the keys; the line under it says what a press sends.
- Macro: the steps, which you drag to reorder and remove with ✕. A press on a Keys step records it again; a Wait step has − and + for its time. **+ Keys** records a new step, **+ Wait** adds half a second.
- Run: **Script** lists the files in your scripts folder; **Refresh** reads the folder again. A chosen script that is no longer there stays in the list, marked missing. **Command** opens a field for one line.

Shortcut, Macro and Run each keep what you gave them while the editor is open, so switching between them loses nothing; only the chosen kind is saved. ✓ saves everything and returns to the keyboard; ← leaves without saving, and asks first when something changed.

### Typing and recording

Labels, profile names and commands are typed, and keys recorded, on a small US keyboard in a popup inside the editor, so you never leave it. Nothing pressed there reaches an app: it has no composition, candidates, swipe typing or suggestions, and its keys are the US layout's whatever language you type in.

- Typing: Shift and Caps Lock give capitals and symbols. Enter or **Done** saves, Esc or **Cancel** cancels. In a label, Shift+Enter starts its second line.
- Recording: tap modifiers, which stay lit, then a key: that is one combination, and the next can follow. A press on the chip of the lit modifiers, or **Done**, records them by themselves, as a tap of Super. The icon at the strip's right end takes back the last combination. **Done** replaces the button's keys with what you recorded; **Cancel** keeps what was there. A shortcut takes four combinations, a macro's Keys step 32.
- Hiding the keyboard, or the headset sleeping, keeps the editor and an open popup as they are, with what you typed or recorded, until the keyboard shows again.
- Num Lock and Caps Lock can't be recorded: on the keyboard they are its own switches and never reach an app. Numpad keys record as numpad keys.

## Scripts and commands

A **Run** button starts a program on the device where you created the button. During SteamVR Desktop or a connected Companion session, you see the active PC's buttons. For ordinary Remote Play and Moonlight, you see Steam Frame's buttons.

- **Script** runs a file from `~/.config/framekeyboard/scripts/` on Steam Frame or the `scripts/` directory in the [PC configuration folder](pc-linux.md#pc-data). Full Keyboard creates the folder when you first open the list. It shows up to 64 regular files and skips folders, links and hidden files. It checks the filename again on each press. Executable files run directly. Other scripts, including files without an interpreter line, run through `/bin/sh`.
- **Command** runs one line of up to 512 bytes through `/bin/sh -c`.

The program starts in your home folder, with nothing for input or output, in a session of its own, and keeps running after the keyboard quits, restarts or updates. Its environment is the keyboard's, without what starting the keyboard added. A press starts one program; more presses on the button are ignored until that start is reported. If a script is missing or can't be run, a message names the button. A command always starts its shell; what the command then does is not reported.

## Streams from your PC

In SteamVR Desktop and [Steam Frame Companion mode](pc-linux.md#flatscreen-steam-remote-play), the bar follows the app in focus on the PC. A profile assigned on one PC has no effect on other PCs or Steam Frame. **Manage** on the headset edits the headset's profiles. To change a PC command, edit it on that PC.

Without the companion, [Streaming support](streamed-games.md#through-steams-own-streaming-streaming-support) and Moonlight pass shortcuts and macros to the PC as key presses. See [shortcuts and macros in a stream](streamed-games.md#shortcuts-and-macros-in-a-stream).

### Sharing profiles

[Device sync](pc-linux.md#sync-with-steam-frame) shares profile names, shortcuts and macros. For a Run button, other devices receive its label, owner and identifiers. Commands, scripts and app assignments stay local. Renaming a profile preserves its assignments on each device.

In **Manage**, a headset or monitor marks a Run button from another device. Select it to see the owner. You can delete it after confirming the warning. Saving removes it from the owning device the next time the devices sync. Deleting a shared profile also deletes that profile on paired devices. Neither action deletes a script file.

A profile containing only another device's Run buttons appears as an empty bar. Turn on **Settings → General → Hide empty profiles** to skip it in the picker and automatic selection on this device. You can always find it in **Manage**.

## Privacy

- Labels, profile names, recorded keys, commands and script names are never logged.
- For an app you assign, its ID (a Steam ID, a program's file name or a Desktop app's ID) and its name are saved in `shortcuts.json`.
- Names found for Steam games and Desktop apps are kept, with their IDs, in `~/.cache/framekeyboard/app-names.json`, at most 256, also for apps you did not assign. They are never logged, and an uninstall removes them.
- The bar never uses window titles to tell apps apart. Nothing in a shell's protocol or the instance socket can add, change or press a button.

## Limits

- Labels and names are typed with the editor's US letters. A label in another script can only be written into `shortcuts.json` by hand.
- The recorder offers no F13 to F24: on the headset most of them are system keys, such as System Settings and microphone mute. A hand-written file can still use them.
- There is no list of installed apps or Steam games to start; Run starts a script or a command.
- No icons on buttons, no keys held down by a button, no macro steps that type text, and no endless repeat.

The file's format, limits and backups are in [configuration](configuration.md#shortcut-bar).

The Debug card of development builds has a button that adds sample profiles, and probe programs for the headset are listed in [building](building.md); neither is part of a release.
