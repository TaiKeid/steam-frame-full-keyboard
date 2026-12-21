# Dictation

Dictation turns speech into text. Speak into the keyboard's editor, correct the draft and press **Send** when ready. With **Type as I speak**, recognized text goes straight to the focused application. The Frame records audio and splits it into phrases in both modes.

## Recognition modes

The **Dictation** setting chooses one of three modes:

- **Off.**
- **On device** (default) runs Cohere Transcribe 2.0 Nano and multilingual Whisper small offline on the CPU. The selected keyboard language and script determine which engine handles each phrase.
- **Self-hosted** (`server`): a speech server the user runs on a computer with a capable GPU. The reference setup uses multilingual Whisper large-v3-turbo. A hosted OpenAI-compatible provider can take its place through `config.json` (see [hosted providers](#hosted-providers)).

For offline use, open **Settings → Dictation**, leave **On device** selected and press **Download** beside **Model**. Confirm the 588 MB download and choose **Apply and save** if you changed modes. Already have Whisper? You can keep using it or press **Download** to add just Nano (323 MB).

**On device** keeps every phrase on the Frame. The automatic choice between Nano and Whisper needs no setup. **Fall back to on device** is a separate, optional switch for **Self-hosted**. With the local models ready, it lets the headset take over when the server is unreachable or times out.

### Why on device uses the CPU

- **The GPU belongs to VR.** The headset renders the dashboard, the keyboard and any game on it. Whisper on the Frame's GPU made the dashboard barely responsive, heated the SoC, drew about 17 W, and ggml's Vulkan scheduler aborted on a short clip. A recognizer that can stall or crash rendering is not acceptable in a headset, so the engine is built without a GPU backend.
- **Recognition runs at low priority.** Each engine uses four CPU threads at `nice 10`. See the [Frame measurements](#frame-measurements) for processing time and memory use.
- A self-hosted server can run larger models and use a desktop GPU. The server comparisons below used Whisper small as the on-device baseline.

### What the keyboard configures

- The keyboard asks only for the server's address, as `host:port`. Model choice and every other recognition setting live in the server's own configuration. An optional model name exists only in `config.json`, for servers without a default model.
- Full Keyboard does not ship, build or vendor a speech server. Users run an existing OpenAI-compatible server; the [setup guide](speech-server.md) describes a reference setup with whisper.cpp's `whisper-server`.

## Languages

- Every bundled language profile offers dictation except Japanese JIS, which types through the system's own input method and so cannot receive dictated text. A profile without dictation support hides the mic key.
- With both models installed, Nano handles Arabic, Dutch, English, French, German, Greek, Italian, Japanese, Korean, Polish, Portuguese, Simplified Mandarin Chinese, Spanish and Vietnamese. The keyboard supplies the selected language. It does not detect a different spoken language automatically.
- Whisper handles the other 33 language codes, including Czech, Russian, Turkish and Ukrainian. Traditional Pinyin, Zhuyin, Quick and Cangjie use Whisper with a Traditional Chinese hint. A custom `zh` profile without an explicit `Hans` script also stays on Whisper.
- Japanese dictation can return kanji and kana regardless of whether you type with Romaji, Kana or Flick. For Mandarin, [profile settings](configuration.md#dictation) select the intended script. Recognition can still mix character forms, so review the draft before sending.

## Mic key

The mic key is the tall key at the bottom of the side column, below Cut, Copy and Paste and the small emoji key above them (see [emoji picker](emoji.md#side-column)). It is shown only when dictation is usable in the chosen mode for the active language (see [mic key visibility](#mic-key-visibility)); otherwise its slot stays empty.

- **Normal mode:** pressing the mic key enters dictation mode and starts capturing at once.
- **Type as I speak:** pressing it starts capture without leaving the normal keyboard.
- **While capturing:** five vertical bars replace the mic icon. They stay in place while the speech level passes through them from right to left, each bar easing to its new height; the left ones are fainter. They are flat during silence, and silence repaints nothing.
- **Start and stop felt in the hand:** when listening starts, the controller that last pressed gives two light rising ticks; when it stops, for any reason, one soft low pulse. Silence or a full editor can end listening while the eyes are on the text.
- **While recognizing.** A bright segment circles the key's border while the keyboard waits for a completed phrase. It starts after you finish speaking.
- **Where speech is recognized:** a small icon in the key's top-right corner says where phrases go: a headset for On device, a computer for Self-hosted, a cloud for a hosted provider. It tells before anyone speaks whether audio leaves the headset. In the editor it sits left of the counter. With fallback enabled it shows the headset during the active server’s retry interval. It returns to the computer or cloud for fresh speech when that interval expires, the server recovers or the selected route changes. Speech already buffered for local recognition stays local. A late result from an older route cannot change the indicator.
- **During a model download.** A slim bar on the mic key shows progress. You can start a new recording once the transfer stops and the selected recognition mode is ready.

## Dictation mode

### Dictation mode layout

- An editor replaces the function-key row and the reading line's room above it, so the keys keep their size and place in every language, Japanese, Chinese and Korean included. Esc stays at its left; the flick layout's kana page, which has no Esc, gets one in the side column's top slot.
- **Hidden:** F1–F12, Print Screen, Scroll Lock, Pause, Tab, Insert, both Ctrl keys, Super, both Alt keys, Steam and Menu, and the Cut, Copy and Paste side keys, which act on the focused application.
- **Send** takes the place of the right-hand Alt to Ctrl keys. Layouts without them put it in Tab's place, and the flick layout's kana page, without Tab either, in the emoji key's.
- **Undo last phrase** takes the freed side space directly above the mic key, as tall as it.
- **Cut, Copy and Paste,** shown as icons, take the left Ctrl, Super and Alt keys' places. Layouts without them, such as flick, stack the three above a shorter Undo in the side column, over the mic key.
- Letters, digits, punctuation, Shift, Caps Lock, Backspace, Delete, Enter, the arrows, Home/End and the number pad stay and edit the editor. PgUp/PgDn scroll it by a page, locally.
- The keyboard's messages show in the toolbar row instead of on the card above the keyboard, wrapping onto a second line when long; one too long for two lines of the space left stays on one and scrolls under the laser. Messages about a stopped Send stay on the card (see [Send](#send)).
- The toolbar stays. Listening continues under Settings, which waits only while Send runs. Applying a change to the language or recognition settings, Reload, the server test and downloading a model pause it. Delete waits until listening has stopped and all pending recognition has finished. Phrases recorded before such a change are still recognized with the server and model they were recorded for, even when listening resumes before they are done. The language and haptic sounds buttons wait until no phrase is being captured, recognized or typed, and the swipe button waits while the editor can't be typed in. X, Pin, Recenter and Esc keep working.
- Letters swipe as on the keyboard while the editor can be typed in. The emoji key is unavailable in dictation mode.
- The editor is a well recessed into the case, darker than it on dark themes and lighter on light ones, with every color taken from the theme.

### Capturing

- The mic key starts and stops capture: start, pause, resume, pause. The mode is left with Send, which commits, or Esc, which discards.
- **Pause:** the phrase being spoken ends at the pause, and its audio is still recognized and inserted. Resuming starts a new phrase.
- **Editor while capturing:** the existing text is grayed out and read-only; the insertion point stays visible.
- **Phrases:**
  - The Frame splits speech at pauses of about 0.6 s, and at 25 s at the latest.
  - Each phrase is sent to the recognizer while capture continues, and is inserted at the cursor as soon as its text returns.
  - It appears word by word, one word every 20 ms, as if typed very fast; Japanese and Chinese, without spaces, appear a character every 10 ms. Typing into the editor waits until it has appeared, and Esc or the mode's keys show the rest at once.
  - Silence is never sent. Whisper invents text for empty audio, such as " you" for half a second of silence.
- **Context.** Nano receives audio and a language code. For Whisper and compatible servers, the profile hint and text before the cursor share a 200-character prompt. [Shell-selected servers](integration.md#dictation) receive only the profile hint. A queued phrase keeps the profile and permissions it had when captured.
- **Order:** resuming while a phrase is still pending queues the new audio, and phrases are inserted in order.
- **Late text:** a phrase is inserted at the cursor as it is when its text arrives, even if the cursor moved or the text changed meanwhile.
- **Waiting:** if a phrase takes longer than about 1 s, a band over the editor's foot says it is waiting for recognition.
- **Automatic stop.** Listening stops after 60 seconds of silence, when the editor reaches 5,000 characters or when capture or recognition fails. A minute of continuous speech can span several phrases in the same draft.

### Script prompts

For Whisper, a language profile can put a short sentence of up to 60 characters before the context:

- **Chinese.** Whisper uses the hint `好的，没问题。` for Simplified Chinese and `好的，沒問題。` for Traditional Chinese. Both help with punctuation.
- **Japanese:** はい、そうですね。. Without it Whisper often leaves out 、 and 。, and a context without them makes every following phrase leave them out too.
- **English, Spanish and the other languages** have none.

Short conversational sentences are used rather than descriptions such as 以下是普通话的句子。: Whisper repeats descriptive prompts as text on short unclear phrases, while these give fewer invented phrases than no prompt at all. A conversational English prompt made Whisper invent "Thank you." more often, and Spanish prompts did not help, so neither language has one.

### Joining and cleanup

- **Spaces:** in space-separated languages a space is added at either edge where needed; in Japanese and Chinese, none.
- **Casing.** The keyboard preserves the recognizer's casing unless the field requests a change. For queued phrases and live words, language-specific casing and spacing follow the original capture.
- **Final period:** when text follows the cursor, the phrase's final period is dropped.
- **Cleanup of returned text,** which is untrusted input:
  - It must be valid UTF-8, or the phrase is dropped. Whisper can emit invalid UTF-8.
  - Control characters are removed.
  - Non-speech annotations such as `[BLANK_AUDIO]` and `(music)` are removed.
  - Runs of four or more repeated words are collapsed.
  - Text longer than 25 characters per second of audio plus 20 is treated as a failed phrase.

### Editor

- The editor holds plain text with line breaks. Tab characters are not supported.
- **Cursor:** a laser click places it, using Pango's position lookup. The arrows, Home and End move it; Up and Down keep their column, and Home and End follow the wrapped line. Held keys repeat after 0.5 s, every 40 ms.
- **Selection:** Shift with the arrows, Home or End selects from the cursor, and Shift with a laser click selects to that spot. Dragging on the text still scrolls.
  - A tapped Shift covers one step; holding it for half a second, or tapping it twice quickly, locks it for several, and the next Shift press unlocks it.
  - Typing, Backspace, Delete, Enter, Paste and a recognized phrase replace the selection. Left and Right without Shift end it at that side; any other move or a click ends it where the cursor lands.
  - Send always sends the whole text, whatever is selected.
- **Cut, Copy and Paste:** these keys use a buffer of the editor's own, kept in memory and never logged. They never touch the system clipboard, so Paste only inserts what was copied or cut in the editor, and that text does not reach other applications. Copy and Cut need a selection, Paste needs something copied, and all three wait while the editor is locked. The buffer lasts until the keyboard exits.
- **Scrolling:** the thumbstick scrolls the editor a line a step while the laser points at it. With the dashboard open, the overlay requests SteamVR's scroll events; in passthrough, the stick is read directly, as for the emoji grid. Pressing on the text and dragging scrolls it like a touch screen; a press released where it began places the cursor. Scrolling works while listening too. The view follows the cursor as text is inserted.
- **Counter.** The toolbar counts Unicode code points, including spaces and line breaks. The counter turns amber at `4000/4000`.
  - Typing, swiping and pasting can grow the draft to 4,000 characters. Above that, you can still delete text or replace a selection with an equal or shorter correction.
  - Speech can fill another 1,000 characters. Listening stops at `5000/4000`. Shorten the draft to resume dictating.
  - If a phrase exceeds the remaining space, the editor keeps only the part that fits and warns you. This cancels any earlier **Send** press, even if you are still holding the key. Review the draft and press **Send** again.
- **Undo last phrase:** removes the most recently inserted phrase. Repeated presses remove earlier phrases. A phrase whose text was edited since is no longer undoable; edits before it only move it.
- **Composers:** Japanese, Chinese and Korean composers commit into the editor instead of the application, with the same keys as on the normal keyboard.
  - The editor underlines the reading at the cursor and gives the segment being converted a stronger underline. A reading started over a selection previews the replacement. Committing replaces the selected text. Above 4,000 characters, automatically converted parts of a reading stay in the preview until the whole correction fits. Cancelling restores the selection.
  - Candidates fill the band over the editor's foot while there are any to choose; the text above it stays in view.
  - Any key that edits the editor, the mic key, Send, Undo and a tap in the text commit the reading first. Esc cancels the reading before it acts on the editor. Closing the mode drops a reading not yet committed.
  - If a conversion cannot fit, the reading stays at its original position. Shorten or cancel it before tapping elsewhere, extending a selection or trying Paste or Undo again.
  - Before the mode opens, a reading in progress goes to the application, as before any other key.

### Esc

Esc in dictation mode is local and never reaches the application.

| State | Esc does |
| --- | --- |
| Capturing | Stops capture and discards phrases not yet inserted. Stays in dictation mode, so the text can be edited. |
| Not capturing, editor empty | Returns to the normal keyboard. |
| Not capturing, editor has text | Asks "Discard text?" in an overlay. Discard leaves the mode; Keep returns to the editor. Esc again means Discard. |

### Send

- **Send** types the editor text into the focused application, clears the editor and returns to the normal keyboard. It never presses Enter, so the text waits in the application until you submit it. It is disabled while the editor is empty.
- Press and release **Send** on the same enabled key. Sliding onto it from another key or tapping it while disabled leaves the draft in the editor. Moving the panel or switching pointers while holding **Send** cancels that press.
- If you release **Send** while the other hand holds a letter, tone, pull or candidate, or while a choice is still loading, finish the gesture and review the text before pressing **Send** again.
- If a pending conversion would exceed the typing limit, **Send** leaves the draft open. Shorten the draft or cancel the reading, then press **Send** again. You can send a completed draft of up to 5,000 characters.
- **Enter** in the editor only adds a line break.
- **Line breaks:**
  - Line breaks and spaces at the start and end of a new draft are dropped. Resuming an interrupted Send keeps the spaces and line breaks between the delivered text and the rest of the draft.
  - Those between paragraphs are kept and sent as Shift+Enter, so chat applications insert a line break instead of sending early.
  - A Steam field that holds only one line, such as search, cannot take Shift+Enter. There each run of line breaks, with the spaces around it, becomes a single space, so `a\n\n\nb` is sent as `a b`. Multi-line Steam fields, such as the friends chat message box, keep the line breaks.
- **Delivery:**
  - Text is cut into commits of at most 32 code points through the output queue. Each line break is a native key entry. Each piece goes out once the previous one is delivered, so a failure knows exactly what arrived.
  - Plain text to local applications goes one acknowledged character at a time. Whole commits are unusable there: Gamescope's temporary keymap leaks into the text, and words are lost or reordered even with the Frame idle.
  - With **KDE Desktop Unicode** set to **Paste**, even typed Send can paste non-ASCII chunks inside the Desktop. Each dictated chunk waits for clipboard reads to settle for 100 ms before the next one starts.
  - **Send** defaults to 20 ms between characters. At that pace a 4,000-character draft takes about 80 seconds or longer to type into a local application. Each character also waits for the previous one to be acknowledged. The 10 ms setting is faster but more prone to reordering. Try 30 or 40 ms if characters arrive out of order when the Frame is busy. Other typing keeps 20 ms.
  - **Paste** can deliver long drafts in one go. Send writes the text to the clipboard, including line breaks, presses Ctrl+V or the terminal's own paste key and waits for the application to take the text. A terminal with no paste key, such as xterm, still receives typed text. So does a streaming client such as Moonlight, whose PC types a paste itself.
    - The keyboard owns the clipboard on every X display, since Steam uses `:0` and the applications it starts use `:1`, and Gamescope does not copy one to the other. Only the X display receiving keyboard input can confirm an X paste. If the display cannot be identified, Send keeps the draft. It also sets the clipboard of SteamOS's Desktop, which keeps its own; while the Desktop has the keys, Ctrl+V is pressed only once that clipboard holds the text, and otherwise the text stays in the editor. It answers requests for its own text and never asks for anyone else's. The text stays there until something else is copied or the keyboard exits.
    - Gamescope fetches a new clipboard at once, so Send waits 150 ms before Ctrl+V; it finishes 100 ms after the application's request, so the text is inserted before later keys.
    - If the keyboard learns that another copy has replaced its clipboard selection before the paste key goes down, it stops the shortcut and keeps the draft.
    - Send waits up to 2 seconds for readers of that draft on the destination clipboard. Reads on the other clipboard and reads that started before the paste key went down cannot confirm delivery. A clipboard manager may finish while the application is still reading. If a transfer stalls or fails, even before the first byte, the editor keeps the draft and marks it as possibly delivered. Check the target before sending again.
    - Steam's own fields reached through native keyboard replacement, and games Steam streams from a PC with Streaming support, keep the direct path, which already inserts text at once; the clipboard cannot reach them. A stream's PC gets the text as text: a Windows PC types it, a Linux PC ignores it ([streamed games](streamed-games.md#through-steams-own-streaming-streaming-support)).
    - If the application expects a different shortcut, switch **Send** back to typing.
  - Sending waits until no key is held, so a held modifier cannot turn letters into shortcuts.
  - The editor is locked and shows progress while sending: delivered text leaves the editor as it goes, the rest is dimmed without a caret, and the counter shows `Sending 120/412`. Esc stops sending.
- **Failure:** if delivery fails or is interrupted (Esc, hiding the panel, losing or changing the target, or no delivery progress for 5 s), the unsent remainder stays in the editor and the mode stays open. Send continues from there. The message saying so shows on the card above the keyboard, not in the toolbar row, so it is seen from the window being typed into.
  - Text the target acknowledged leaves the editor.
  - A commit that timed out may have arrived anyway, so the editor underlines the text that may have arrived in amber: the one character that timed out when text went one character at a time, or the whole commit otherwise. Editing the marked text removes the mark.
- **Send while capturing** stops capture and waits for pending phrases. Each phrase keeps its recording-time limit even if Settings changes (35 s on device, 15 s with a server, 45 s with a usable local fallback). The wait restarts when the next phrase reaches the front of the queue. Esc or a cut-off phrase cancels the wait and keeps the draft open.
- **Target:** Send types into the window that has keyboard focus when it is pressed. If focus moves while you hold Send or while the press waits for conversion, releasing it keeps the draft in the editor. If another window takes focus once sending has started, by a click or because closing the dashboard moved the focus, Send stops there, and the rest stays in the editor, marked in amber where it may have arrived; Send again types it wherever focus is then. Inside SteamOS's Desktop, switching windows also stops Send, even when both windows belong to the same application. A focus change during Paste stops any remaining paste keystrokes.

## Type as I speak

The **Type as I speak** switch on the Dictation card skips the editor. The mic key starts and stops capture on the normal keyboard, and each phrase is typed into the focused application as soon as its text returns. Turning it on from dictation mode returns to the normal keyboard.

- **Live words,** with a server: while a phrase is spoken, the helper recognizes its audio so far once 1.5 s are in and then every second, whenever nothing else waits. A word is typed once three guesses in a row agree on it exactly, never the newest guess's last word, which may be cut off mid-word. When the phrase ends, its final text types the rest, continuing where the typed words end in it by the cheapest alignment, in which one word may also stand for two, so a word the final text added, dropped or rewrote (such as "twenty five" becoming "25") is neither repeated nor lost. Typed words are never revised.
  - Three exact agreements stay close to the error rate of recognizing each phrase whole while typing most words seconds before the phrase ends; fewer guesses or a looser match lock in early words that Whisper later changes.
  - The prompt is asked for once, before the first partial, and the final request reuses it, so the phrase's own early words never become its context.
  - Each partial uploads the phrase so far: several times the audio of the final request alone, still only to the configured server.
  - Live words stay server-only: on device, recognizing every second would keep four cores busy. The editor does not use live words.
- On device, **Type as I speak** waits for each complete phrase. [Recognition time](#frame-measurements) varies with the model and phrase length.
- No character limit and no counter; the output queue paces delivery.
- **Order:** each phrase goes into the output queue after keys already queued, cut into commits of at most 32 characters, the most the local text path takes at once. While the queue is full, a composer reading is in progress, or a failure waits for its retry, recognized phrases wait in order. More than about 1000 characters waiting pause listening, with a message; what was said still types.
- **Delivery:** phrases follow the **Send** setting. Typed, they go out a character at a time at the chosen pace. With **Paste**, each phrase replaces the clipboard and is pasted with Ctrl+V like Send's text; the next phrase waits until clipboard reads have finished and stayed quiet for 100 ms. The shortcut waits for held keys to be released and for any reading to be committed or cancelled, even if you started composing after the clipboard write. If earlier typing or a modifier in the shortcut is still waiting for the app to respond after two seconds, listening pauses. Press Enter to retry the unsent phrase. Once the paste key goes down, a failed or stalled transfer pauses listening without automatically repeating the phrase. Check the target before pressing Enter to continue with any later phrases, or Esc to drop them. Steam's own fields, and games Steam streams with Streaming support, keep their direct path. If the clipboard is unavailable, as SteamOS's Desktop's own can be while the Desktop has the keys, or Ctrl+V cannot be pressed, the session types instead; if the application does not take a pasted phrase within 2 s, listening pauses, since it may still arrive.
- **Uncertain delivery:** if a phrase fails partway, listening pauses and a message above the keyboard asks for Enter. Enter retries only the characters that had not arrived, then the waiting phrases follow. Esc drops them instead, with the waiting phrases. A phrase the target refuses outright waits at the front, and Enter, which is then not sent, tries it again.
- Undo last phrase is not offered, because the cursor in the target may have moved.
- Esc while capturing, or while phrases are still to be typed, stops capture, drops what is not yet typed, and is not sent. Otherwise Esc is the normal key.
- **Switched off mid-session:** turning Type as I speak off leaves a session still at work running until the mic key next opens the editor. Opening it ends that session and drops its phrases not yet typed, so speech in the editor always waits for Send.
- **Mic key while capturing** stops capture. The phrase being spoken is still recognized and typed.
- In space-separated languages, every phrase after the first in a capture session starts with a space. The prompt's context is the phrases typed in that session, at most 200 code points, kept in memory only.
- Other keys keep typing while capturing.

## Dashboard, passthrough and focus

- **Dashboard closed while capturing:** passthrough is turned on automatically, so the keyboard stays open and capture continues, even if Steam asks to close the keyboard. That passthrough is tracked apart from the user's own toggle; the toolbar button shows either, and turning it off ends both. It stays on until dictation mode ends; with Type as I speak, until the last phrase is typed. Only when this turns passthrough on, a message explains it for 5 s, in the editor's band or, with Type as I speak or Settings open, on the message card above the keyboard. It leaves sooner when passthrough ends or the dashboard reopens, and any newer message replaces it and stays. With passthrough already on nothing switches, so nothing shows.
- **Dashboard closed while not capturing:** the keyboard hides as usual. The dictation state (mode, editor text, cursor, scroll) is kept in memory and restored when the keyboard opens again. A paused editor whose capture already turned passthrough on stays open, because that passthrough lasts until the mode ends.
- **X** discards everything, without asking: capture stops, pending phrases and the editor text are dropped, and dictation mode ends.
- **Typing target lost,** for example when Steam's field closes:
  - **Editor mode:** dictation continues into the editor and the panel stays open, so the user can select the right field and Send there. In replacement mode, dictation holds the panel while it listens, has phrases on the way, sends, or has text. Without a Steam field the editor keeps working but nothing is sent: Send is disabled and the editor says "The text field closed. Select a text field to send." The focused application never receives text it did not ask for. A new field takes over through the usual handoff, and the stock keyboard's fallback always wins over the hold. Steam's keyboard opening for a field Full Keyboard cannot type into, such as one in an embedded web page, hides the panel while it is up; the editor and its text come back when it closes. A Send under way stops when its field closes or another field takes over, also between two of its pieces, and the rest stays in the editor; a Send still waiting for phrases is dropped, so nothing continues into the new field by itself.
  - **Type as I speak:** capture stops at once, and phrases not yet typed are discarded, including text already queued for the old field. The card above the keyboard says "Dictation stopped: the text field changed." Full Keyboard can distinguish Steam field requests and fields that a shell identifies with separate contexts. For ordinary applications it detects window changes as described below.
- **Another window takes focus** while Type as I speak types into a window, by a click or because closing the dashboard moved the focus: the session types into the window focused when its first phrase went out, not when the mic key was pressed, so typing stops there and listening pauses. While Steam's page has the keys nothing goes out, so a focus change then stops nothing; the window picked next decides. The card above the keyboard says "Another window took focus. Click where the rest should go and press Enter, or Esc to drop it." A key or phrase queued behind the rest, such as an Enter pressed to send the message, is dropped with the stop, and the card then adds "Queued actions and later text were discarded." Enter types the rest where focus is then and the session continues there; Esc drops it. Opening the dashboard to pick the window keeps the rest: while Steam's page has the keys nothing is typed, and Enter and Esc are not sent. Only the character being typed at the click may reach the other window. Closing the dashboard without moving the focus types on as before.
- **Switching windows inside SteamOS's Desktop** can also pause Type as I speak between phrases, even when both windows belong to the same application. Press Enter in the intended window to continue, or Esc to discard the rest.
- **Settings actions that end dictation:** **Use Steam keyboard**, **Download and install update** and **Quit Full Keyboard** ask "This will cancel the current dictation and discard any unsent text. Proceed?" first while dictation is listening, even in silence, while the editor has text or phrases on the way, or while Type as I speak is still typing. An empty, paused editor needs no question, and neither does checking for updates. **Go back** closes the question and nothing happens. Otherwise Use Steam keyboard discards the dictation at once, Quit ends it with the process, and an update stops listening and discards the dictation when the download is ready to restart the keyboard, so a failed download loses nothing.
- **Panel hidden by the keyboard itself:** tracking lost (including taking the headset off), or the watchdog handing a request back to Steam hide the panel, even while dictation holds it:
  - **Editor mode:** listening pauses. Phrases already spoken are still recognized and inserted, and the text stays for the next time the keyboard opens.
  - **Type as I speak:** capture stops and phrases not yet typed are dropped, as when the field changes. Hiding the panel stops it the same way.
- **Headset off:** the headset enters standby a few seconds after it is taken off, and listening stops at once, checked four times a second while listening. The editor keeps its text and says "Listening stopped: the headset was taken off."; Type as I speak stops as when the field changes, with the same words on the card above the keyboard. Phrases already spoken in the editor are still recognized.
- **Sleep:** listening stops in the first frame after wake, with "Listening stopped: the headset was asleep." The keyboard sees a sleep as boot time, which counts suspend, running ahead of the monotonic clock, which does not. The clocks both processes use stop during sleep, so neither treats the other as stalled on wake. A recognition request cut off by sleep fails with its usual error.
- **Update:** pressing **Download and install update** asks first, as above. When the update is ready to install, dictation is discarded, including any started during the download: capture stops, pending phrases and the editor text are dropped, and the helper is stopped. The keyboard restarts anyway, which would lose the text. The handoff starts only once the helper and its recorder have gone.
- **App exit or restart:** the editor text is lost.
- **Unchanged:** held keys are still released on hide and target change, and the stock keyboard fallback is unchanged.

## Errors

Waiting for the recognizer, errors and the discard confirmation appear in a band over the editor, styled distinctly from entered text; errors are amber. In Type as I speak mode they show on the card above the keyboard. The errors reported are:

- no microphone;
- capture stopped by the system;
- on-device model missing or failed to load, or the device taking too long;
- speech server not configured, unreachable or timing out;
- API key rejected, or rate limited by a provider;
- server error, or an unusable reply;
- the helper exited.

On a recognizer failure, capture stops, and the failed phrase and every phrase queued after it are dropped, with the reason shown. Text already in the editor stays.

## Settings

The **Dictation** card is fourth: Languages and Layouts, General, Typing, Dictation, Integration. Cards are 470 px wide, so three show in full and the start of the fourth is cut off at the right edge, hinting that the row scrolls sideways with the stick or the horizontal scrollbar.

- **Dictation** dropdown, saved as `dictation`:
  - **Off**: the card shows nothing else;
  - **On device**, the default;
  - **Self-hosted** (`server`): the user's own speech server.
- **On device:**
  - Local recognition and downloads require an executable Whisper runner. Without it, existing files can still be deleted and a speech server can still be used. A Whisper-only build downloads just Whisper.
  - The **Model** row shows the remaining download size, progress during a transfer or **Ready** when both files are installed. **Cancel** stops a transfer and preserves completed files.
  - Changing the mode, enabling fallback or selecting a different Whisper format can prompt for a download when the required Whisper file is missing. Cancelling the prompt leaves the change unapplied. If Whisper is ready, adding Nano is optional and requires pressing **Download**. During a transfer, listening pauses and the mic shows progress. The draft and pending phrases are preserved.
  - **Delete** removes the selected Whisper format and Nano. When a download or repair is available, a separate Delete button lists the files you can remove offline, including incomplete files.
  - **Format** row, only with `developer_options` in `config.json`, to compare formats: 8-bit (default), 5-bit and 4-bit. 4-bit downloads the 488 MB f16 file and makes a 145 MB model from it, shown as "488 → 145 MB" when Nano is already installed, or "811 → 469 MB" with Nano so it does not look larger than 5-bit.
  - Back discards a pending format change without stopping a confirmed download. If the reopened card needs a different, missing format, Apply waits until the transfer finishes or is cancelled. Downloading that other format requires a new confirmation.
- **Self-hosted:**
  - A **Server** field, saved as `dictation_server`, drawn as a small recessed text field. It holds `host:port`, for example `speech.local:8031` or `192.168.1.20`; port 8031 is assumed when it is left out. The default avoids 8080, which is common and which Steam on the Frame already uses for its own debugging port.
  - **Connection** with a **Test** button, which sends half a second of silence to the pending address before Apply, or to `dictation_url` while that is set. The result is a word or two: Reachable, Unreachable, No answer, Server error, Bad reply, Helper stopped. One Test runs at a time, and after a helper stopped, Test waits until it has exited, at most 10 s. Its answer belongs to the address it checked: an address edited meanwhile stays "Not tested", and only the checked one joins the recent servers.
  - **Fall back to on device** switch, saved as `dictation_fallback`, default off.
- **Send:** the pace (10, 20, 30 or 40 ms) or Paste; see [Send](#send).
- **Type as I speak** switch, saved as `dictation_direct`, default off.

Hosted providers and their API keys are configured only in `config.json` and the key file; the card has no provider presets. Apply keeps `dictation_url` and `dictation_model` as they are in the file, and **Reload config** takes them from it, with `dictation_recent_servers`. All fields are listed in [configuration](configuration.md#dictation).

### Entering the server address

Settings has no text fields of its own, and its cards cover the keys. Selecting the Server field opens an **address popup** over a dimmed Settings, with its own one-line field and a small hardcoded keyboard. The address is set rarely, so this stays deliberately simple.

- **Keys:** lowercase letters, digits, and `.` `-` `:` `[` `]`, the characters a `host:port` address can hold, in a 12-column grid: `Esc 1–0 ⌫`, `q–p - .`, `a–l : [ ]`, `z–m ← → Enter`. There is no Space, Shift, Ctrl, Alt, Super, numpad, swipe or Paste; host names ignore case. Every key acts on press.
- **Editing keys:** Backspace and the arrows, which repeat while held, like the editor's: after half a second, every 40 ms, and on past the panel's edge until the trigger lets go. A clear key beside the field, a circled cross, empties it; it is grayed out while the field is empty. Enter accepts the value as the pending setting, which Apply saves like any other. Esc or the popup's close button cancels. While the popup is open, nothing under it responds; it closes with Settings.
- **No Paste:** Full Keyboard never reads the clipboard, here or anywhere else.
- **Local only:** the popup types only into its field, never into Steam or the focused application, even with Replace native keyboard on.
- **Size:** smaller than the main keyboard, so it fits inside the panel. The layout is hardcoded and does not follow the active layout or language.
- **Validation:** the field takes at most 256 characters, as many as `config.json` accepts. An invalid value keeps the popup open with a short reason in red. A valid address outside the local network shows an amber warning that speech would cross the internet unencrypted. Private and link-local IPv4 and IPv6, loopback, Tailscale (`100.64.0.0/10`, `*.ts.net`), single-label names and the `.local`, `.lan`, `.home`, `.home.arpa` and `.internal` suffixes count as local.
- **Recent servers:** up to five servers that passed Test, newest first, are offered as chips under the field; one press fills the field. They are saved as `dictation_recent_servers`.

`dictation_server` can also be edited in `config.json`, over SSH or in Desktop Mode, like every other setting.

Full Keyboard does not scan the network. It uses the configured address or provider URL. A **Test** checks the pending address or the configured URL. Queued speech keeps its original destination.

### Mic key visibility

The mic requires a language profile with a `dictation` object. It is unavailable in fields marked as a password or PIN. A model transfer temporarily blocks new recordings in either mode, including starts requested by a shell.

- **On device** requires an executable Whisper runner and a file of the expected size for the selected Whisper format. Whisper alone is enough. Nano alone is insufficient.
- **Self-hosted:** a server address, or `dictation_url`, is set.

## On-device recognition

Recognition on the Frame's CPU when no server is used, or as the opt-in fallback when the server fails.

- **Models.** [Cohere Transcribe 2.0 Nano Q5_K](https://huggingface.co/sakasegawa/cohere-transcribe-2.0-nano-GGUF/tree/4155e4a616703c5ca9c62e75b3fb73c12abaaecf) (323 MB, Apache 2.0) and multilingual Whisper small Q8_0 (264 MB) total 588 MB before rounding individual sizes. A single **Download** installs both. An existing Whisper installation keeps working and needs only Nano. No upgrade downloads files automatically.
- **Installation.** The confirmation lists only the missing files and their combined download size. The helper downloads Whisper first, then Nano, from pinned Hugging Face revisions over HTTPS with restricted redirects. It verifies each file’s byte count and SHA-256 before renaming its private temporary file into `$XDG_DATA_HOME/framekeyboard/models/` (default `~/.local/share/framekeyboard/models/`). Cancellation or failure keeps any completed file. A retry checks installed file sizes and fetches only missing or incorrectly sized files. The local 4-bit conversion has its own expected output size. **Delete** removes both Nano and the selected Whisper format.
- **Engines.** The helper starts one of `framekeyboard-cohere` and `framekeyboard-whisper` as a low-priority child. Both use a JSON header and 16-bit PCM over stdin and a JSON reply over stdout. Nano runs in verbatim mode with an explicit language and no text context. Whisper retains the profile prompt and editor context. Neither engine listens on the network or logs speech.
- **Threads and priority:** 4 threads at `nice 10`.
- **Lifetime.** The worker loads a model on the first local phrase, stops it before switching models and unloads it after about 60 seconds without local recognition. Server requests and an open microphone do not reset this timer. Cancelling an in-flight local request stops its process.
- **Local recovery.** If Nano is absent, fails to run or returns an empty result for detected speech, the same job can use Whisper once within the existing deadline. No retries follow cancellation, timeout, silence or a result rejected by cleanup. Only one final result can reach the keyboard.
- After a failed Nano launch, child exit or two consecutive inference errors, the helper keeps using Whisper for 60 seconds before trying Nano again. An empty result or a clip reaching its decoding limit can fall back individually without triggering this cooldown.
- **Time limit.** Startup, Nano and any Whisper retry share a single 30-second local budget per phrase. With server fallback, that budget starts after the server attempt. The error message identifies which phase timed out.
- **Server fallback.** With **Fall back to on device** enabled, an unreachable server or a timeout sends the complete phrase through the same local model selection. Live previews pause. After a connection failure or timeout, new speech stays on the Frame for 30 seconds. A successful **Test** of the same server can end this wait early. Pausing and resuming with the same endpoint keeps the original deadline, even across language changes. A different endpoint starts with no delay. The [mic icon](#mic-key) reflects the current destination.
- **Buffered speech.** A phrase containing audio taken during local fallback stays on the device, including its pre-roll and live guesses. The worker keeps that decision even if the server recovers while the phrase is queued. Since recorder bytes have no timestamps, a read crossing the retry boundary and its buffered backlog also stay local. The next fresh phrase can use the server again.

### Frame measurements

With SteamVR running, both engines transcribed the same 80 FLEURS recordings on the Frame using four CPU threads. The sample had 20 clips each in English, Spanish, Japanese and Mandarin, lasting 5–15 seconds. Times exclude model loading, speech capture and the pause that ends a phrase.

| Measurement | Nano Q5_K | Whisper small Q8_0 |
| --- | ---: | ---: |
| Median recognition time | 1.03 s | 1.92 s |
| 95th percentile | 1.47 s | 2.15 s |
| Peak process memory | 442 MiB | 471 MiB |

Phrase length matters. For 16 three-second excerpts, median recognition took 0.38 s with Nano and 1.77 s with Whisper. On eight longer clips of about 22–25 seconds, the medians were 2.56 s and 2.33 s respectively. These small samples describe prerecorded audio. Memory varies with the clip, and the tests did not measure battery life or game performance.

### Why these model choices

The following comparisons cover Whisper small only. The **Format** setting changes Whisper while Nano stays at Q5_K.

- **8-bit:** 4- and 8-bit models use ggml's ARM int8 matrix paths (`i8mm`, `dotprod`); 5-bit has none and takes about 2.5 times as long. 8-bit has the best accuracy, is only 0.1–0.2 s slower than 4-bit, and is hosted ready-made at the pinned revision, so the Frame needs no conversion step. 4-bit loses about a point in Spanish.
- **Multilingual Whisper** covers every supported language, including English. The English-only version showed no improvement in the English test.
- **4 threads:** fewer are clearly slower (about 3.3 s with 2 and 2.4 s with 3 for a 10 s clip); 6 saves only 0.1 s.
- **30 s window:** Whisper's normal window makes latency nearly fixed, so a 3 s phrase takes almost as long as a 10 s one. A window sized to the clip is faster, but made every model repeat sentences on some clips and turned large-v3-turbo into mixed-language gibberish, so the full window is always used.

| Whisper on the Frame (4 threads, `nice 10`) | Word errors | 3 s phrase | Peak memory |
| --- | --- | --- | --- |
| small 4-bit (`q4_0`) | EN 5.4%, ES 6.5% | 1.8 s | 312 MiB |
| small 5-bit (`q5_1`) | EN 5.4%, ES 5.4% | 5.1 s | 352 MiB |
| small 8-bit (`q8_0`, default) | EN 5.2%, ES 5.4% | 1.9 s | 426 MiB |

## Microphone

- **Capture:** the helper records 16 kHz mono 16-bit audio with a `pw-record` child, about 32 KB a second. `pw-record` itself uses about 0.4% of a core on average and about 8 MiB.
- **Voice filters:** SteamOS links WirePlumber "smart" filters in front of the default source: a mic EQ, WebRTC echo cancellation with automatic gain, and noise suppression. Their noise suppression mutes stretches of speech to exact zeros and mangles sentences, while the raw microphone transcribes nearly word for word.
- **Raw microphone:** WirePlumber redirects any stream aimed at the microphone or a filter stage to the filter chain, and PipeWire's default socket may not create links. So at capture start the helper looks for the one microphone that smart source filters target (`pw-dump`), starts `pw-record` without automatic linking, and links the microphone's channels to it through the session manager's socket, `pipewire-0-manager`. Without that socket, a single clear target or a working link within 1 s, it records the default source instead. A linked recorder that delivers nothing for 1 s, such as after a lost link, is replaced by the default source for the rest of that capture. Without a game this records the same audio as the default source.
- **Game sound:** the raw microphone hears what the speakers play too, quietly. The filters stay linked when idle and run only while something records through them, such as a game's voice chat or a streamed session. While they run, found at capture start or at a phrase start at least 20 s after the last look, a message says "Game sounds may be picked up during a play session." until capture stops or a later look finds them idle, in Japanese or Korean with those languages. In dictation mode's toolbar row, a message too long for two lines of the space left stays on one, cut off, and scrolls only while the laser points at it, repeating until the laser leaves. Then the pass under way finishes and the text returns to its start. A game that records nothing is not noticed. With game sound under the speech, pauses are found less often, so phrases can run longer.
- **Only while worn:** the Frame runs its microphone only while the headset is worn. Off the head, the source delivers exact zeros at the normal rate, not an error, so a session ends through the 60 s silence stop.
- Each capture has its own pre-roll and noise history. Pausing finishes any active phrase on its original target and discards unclaimed samples before another capture starts.
- **Noise gate:** the default source has a noise gate that outputs exact zeros about 1 s after the input drops below its threshold, and holds open through pauses of about 1.5 s between words.
- **Phrase detection:** energy-based, with an adaptive noise floor, 0.3 s of pre-roll, an end after 0.6 s of silence and at most 25 s per phrase; the cheapest detection, in line with keeping Full Keyboard light. Exact zeros mean certain silence, but the gate's hold is longer than the end-of-phrase pause, so the floor is the quietest open-gate frame of the last 2 s, ignoring zero frames. Until it has 0.5 s of open-gate audio a default floor is used, and each phrase is re-checked against the floor when it ends, so steady noise at the start of a session is dropped rather than sent. Detection counts samples, not wall-clock time.
- **Other voices:** the microphone picks up nearby speech, such as a video playing on a phone across the room, and dictation transcribes it like the user's own.

## Speech server

### Protocol

For a server entered as `host:port`, the keyboard sends a complete phrase in a plain HTTP request using the OpenAI-style transcription format. [Live words](#type-as-i-speak) can also send partial audio before the phrase ends.

- `POST http://<host>:<port>/v1/audio/transcriptions` as `multipart/form-data`, with these fields:
  - `file`: the phrase as a 16 kHz mono 16-bit WAV, always named `phrase.wav`;
  - `language`: the Whisper code from the language profile;
  - `prompt`, when present, contains the profile's script hint and any permitted context. A server chosen by a shell receives only the profile hint.
  - `response_format=json` and `temperature=0`.
- The reply is JSON with a `text` field.
- **Path fallback:** if the server answers 404 on `/v1/audio/transcriptions`, the keyboard tries whisper.cpp's default `/inference` once, with the same fields, and remembers which path worked. A `whisper-server` started without `--inference-path` therefore works too.
- **Model name:** sent as `model` only when `dictation_model` is set in `config.json`. Some servers need it, for example Speaches unless a default model is configured; `whisper-server` ignores it.
- **Server-side configuration:** the model, GPU, threads and decoding options belong to the server's own configuration.
- **Timeout:** 3 s to connect and 10 s per phrase. A refused connection is retried once; that is safe because nothing is typed before the text returns. A connection that timed out is not retried, since it already took the whole 3 s.
- **One recognition request at a time.** The keyboard supplies the prompt when the helper reaches a phrase. It can include the preceding phrase as inserted or edited. With live words, the first partial request and the final request share the same prompt.
- **Reply limits:** a reply larger than 64 KB is rejected before it is parsed, and only the `text` field is read.
- **API key:** when a key file exists, it is sent as `Authorization: Bearer <key>`, only over HTTPS, and only to the host of the configured URL. Redirects are never followed. A rejected key (HTTP 401 or 403) and a rate limit (HTTP 429) get their own error messages.
- **Test:** sends half a second of silence and expects a valid reply. A reply with empty or invented text passes: any valid reply with a `text` field shows the server is reachable and speaks the protocol.

The server needs no session state between requests. A second of uncompressed speech takes about 32 KB. Live previews send the growing phrase repeatedly.

### Hosted providers

There are no provider presets in Settings. A hosted provider is set up in `config.json`:

- **`dictation_url`:** a full base URL such as `https://api.groq.com/openai/v1`. It takes the place of `dictation_server`, and the keyboard appends `/audio/transcriptions`. Only `http` and `https` are accepted. While it is set, the Dictation card's **Test** checks this URL rather than the Server address field.
- **`dictation_model`:** the provider's model name, for example `whisper-large-v3-turbo` on Groq.
- **Key file:** `~/.config/framekeyboard/dictation-key`, readable only by the user, holding the API key on one line.
  - The user fills it in Desktop Mode, by pasting into a text editor, or over SSH. Full Keyboard never reads the clipboard.
  - The key is never written to `config.json`, which users share in bug reports, and never appears in logs, arguments or the environment. The helper reads the file itself.
  - `uninstall.sh --purge` removes it with the other settings.
- **Providers known to speak the protocol:** Groq, OpenAI and Mistral, each at `/v1/audio/transcriptions` (Groq under `/openai/v1`). Their prices and models change; the setup guide points to them without promising either.
- **Not supported:** providers with their own protocols, such as Deepgram and ElevenLabs.

### Reference server

The reference is whisper.cpp's `whisper-server` (v1.9.5) on the user's computer:

- **Model:** large-v3-turbo, quantized q5_0.
- **Backend:** the computer's GPU.
- **Window:** Whisper's normal 30 s window, never a window sized to the clip.
- **Path:** `--inference-path /v1/audio/transcriptions`.
- **Decoding:** non-speech tokens suppressed (`--suppress-nst`), no timestamps (`--no-timestamps`).
- **No `--convert`:** the keyboard already sends 16 kHz mono WAV, and uploads are then decoded in memory. With conversion on, the server writes each upload to a temporary file.
- **Logging:** without `--print-realtime`, the server prints no transcripts; it logs each upload's file name, length and language.
- **Network:** listening on the LAN address on port 8031 (`--host <LAN address> --port 8031`).

The exact commands, running it as a service, and checking it are in [speech server setup](speech-server.md#server-options).

### Why large-v3-turbo on a GPU

Measured with 80 FLEURS test clips (CC-BY-4.0), 20 each in English, Spanish, Japanese and Chinese, 5–15 s long; English and Spanish scored by word error rate, Japanese and Chinese by character error rate, punctuation removed:

| Model and setup | EN | ES | JA | ZH | 3 s phrase |
| --- | --- | --- | --- | --- | --- |
| large-v3-turbo q5_0, desktop GPU | 3.4% | 2.6% | 3.3–3.5% | 9.8–9.9% | 0.09–0.24 s |
| large-v3 q5_0, desktop GPU | 2.9–3.4% | 2.6% | 2.8% | 9.5–9.6% | 0.15–0.32 s |
| medium q5_0, desktop GPU | 3.4% | 3.5% | 6.2% | 10.3% | 0.12–0.19 s |
| medium q5_0, desktop CPU, 8 threads | 3.4% | 3.5% | 6.2% | 10.3% | 0.84–3.88 s |

- **Turbo is the right default:** close to large-v3's accuracy at medium's speed or better.
- **Hardware.** The desktop GPU in this test answered in under half a second. CPU timings varied substantially. Results can also differ slightly across backends.
- **First request:** a GPU backend can take several seconds on the first request of a new process while it prepares itself, so a long-running server pays this once.
- **Chinese** stays around 10% for every model, partly from how the reference text writes numbers and wording.

### Compatible servers

Any server that implements the OpenAI-style transcription endpoint should work; `whisper-server` is the measured reference. Users can choose:

- **whisper.cpp `whisper-server`:** the reference. Small, and runs on Metal, CUDA or Vulkan.
- **Speaches** (formerly faster-whisper-server): Docker, mainly NVIDIA GPUs. It needs a model name unless a default is configured.
- **LocalAI:** a general self-hosted OpenAI-compatible server that can use whisper.cpp.

Servers with their own protocols, such as Home Assistant's Wyoming Faster Whisper, are not supported.

### Setup

The repository ships instructions only, no server code; they are in [speech server setup](speech-server.md). They cover installing or building `whisper-server` on Linux, macOS and Windows with a GPU backend, downloading large-v3-turbo, the start command, running it at login or as a service, binding it to the LAN address and firewalling it, and checking it from another machine with `curl` before using it from the keyboard.

## Privacy and security

- **When audio leaves the Frame.** Only **Self-hosted** sends speech to the configured endpoint. It can send live previews, complete phrases and queued speech after capture stops. The prompt can include text from the editor or prior phrases. **Test** sends synthetic silence. Audio captured during local fallback stays local, including any part of the next phrase that was already buffered.
- **On the Frame:** audio and editor text stay in memory only. No audio, transcript or editor text is logged or written to disk; the log records only lengths, codes and why a session stopped. The helper inherits no output, sends fixed error codes, and puts no text or audio into arguments, the environment or files. Neither the helper nor the engine can dump core.
- **Clipboard:** the keyboard never reads the clipboard. It writes it only when Send, or KDE Desktop Unicode on the Typing card, is set to Paste, and when it types characters beyond ASCII into Moonlight ([streamed games](streamed-games.md#through-moonlight)); it then holds just that text.
- **Plain HTTP on the local network:** host and port only means no encryption or authentication. Anyone on the local network can reach the server, and audio and text cross the network unencrypted. Therefore:
  - hosts are not restricted, so hosted providers can be used. When an address is not on the local network (RFC 1918, link-local, loopback, IPv6 unique-local or link-local) or Tailscale (`100.64.0.0/10`, `*.ts.net`, encrypted by WireGuard), Settings warns that it is not local, and for plain HTTP that the traffic is unencrypted;
  - the setup guide recommends binding the server to the LAN and firewalling it;
  - plain HTTP to a local server is accepted without any notice.
- **HTTPS:** an `https` address is verified against the system's certificates, which covers hosted providers. Self-signed certificates get no special handling; users who want encryption on their own network can put a reverse proxy with a real certificate in front of the server.
- **Hosted providers:** audio goes to that company under its terms. API keys go only over HTTPS to the configured host (see [hosted providers](#hosted-providers)).
- **Other voices:** the microphone picks up nearby speech, and dictation transcribes it like the user's own.
- **Server logs:** whether the server logs is up to its configuration; the setup guide points this out.
- **Replies are untrusted input:** they are validated and cleaned as described under [joining and cleanup](#joining-and-cleanup), and in dictation mode they only reach the editor until Send.

## Architecture

| Piece | Responsibility | Notes |
| --- | --- | --- |
| `framekeyboard-dictate` helper (`dictation/dictation_helper.py`) | Microphone capture through a `pw-record` child, speech level, phrase detection, WAV encoding, server requests, reply cleanup, the on-device engine, model downloads | Separate process, so a stuck device or network call cannot block the VR loop. Python standard library only, like the update helper. One worker thread sends requests, so capture never waits for the network. Started on the first use of dictation; idle it uses no CPU and about 21 MiB, and under 1% of a core while capturing. With dictation turned off it exits once Settings has closed and no capture, phrase, Test or download is under way, and the next use starts it again. It runs in its own process group: stopping it signals the group, so the recorder, the engine and a model conversion stop with it, and a helper still there 10 s after it was stopped or lost, or 1 s after at exit, is killed with its group. |
| On-device engines (`src/dictation_engine.cpp`, `src/cohere_engine.cpp`, `src/whisper_engine.cpp`) | CPU recognition with speech.cpp or whisper.cpp | One active child for on-device recognition and the optional server fallback. |
| Helper client (`Dictation`, `src/dictation.cpp`) | Spawns the helper, sends `alive`, validates packets | Text must be valid UTF-8 of at most 8 KB; a reason outside the fixed list becomes `bad-reply`; a helper that exits or sends an oversized packet becomes `helper-exited`. |
| Helper lifetime | Exits on socket EOF, `SIGTERM` or a stall, and stops `pw-record` first | The service keeps helpers alive across a handoff (`KillMode=process`), so the helper must notice the keyboard is gone on its own. `~Dictation` waits up to 1 s for it, then kills it; a killed helper's recorder dies on its next write to the closed pipe. |
| `DictationEditor` (`src/dictation_editor.cpp`) | UTF-8 text with a byte cursor on character boundaries, line layout, limits in code points, selection, the private copy buffer, phrase insertion and joining, phrase undo, context | Pure and host-testable. |
| Dictation layout (`src/dictation_mode.cpp`) | The mode's keys, derived from the active layout as the emoji picker does | The mic key is a `dictation` action at the free side slot in every bundled layout. |
| Send (`src/dictation_send.cpp`) | Cuts the editor text into pieces: commits, Shift+Enter breaks or single-line spaces, each with the editor bytes it covers | App sends one piece at a time through the output queue. |
| App integration | Dictation mode, key routing to the editor, Esc rules, Send, Type as I speak, composer commits into the editor | In dictation mode every key goes to the editor before the composers or the output queue, and a letter can start a swipe while the editor can be typed in; keys still show as pressed and latch through `KeyboardState` as local keys. Typed text reaches the editor through `TextOutput`. Rendering stays free of input delivery. |
| Panel | Editor drawing, grayed text, overlays, counter, mic bars, ring, Settings text fields, address popup | The bars and ring redraw at 30 fps and only the mic key's region, which a partial texture upload copies to the GPU. |
| VR | Passthrough while capturing, stick scrolling in both modes, the dashboard and Steam keyboard request reported to App each frame | |

`--render-dictation` exports an image of dictation mode for reviewing its look, with a sample reading for composer profiles.

### Helper protocol

The keyboard starts `dictation/dictation_helper.py` with `python3 -I` and a private `SOCK_SEQPACKET` socket on descriptor 3. Standard input, output and error go to `/dev/null`. Each packet is one JSON object of at most 16 KB. The helper never prints and has no other channel. A dead helper cannot raise `SIGPIPE` in the keyboard, and transcripts are never logged.

Keyboard to helper:

| Packet | Meaning |
| --- | --- |
| `{"op":"configure","server":"host:port"}` or `{"op":"configure","url":"https://…/v1"}`, or `{"op":"configure","device":"<model file>"}`, with optional `"model"`, `"language"`, `"script"`, `"turkic"`, `"live"`, `"device_prompt"` and `"withhold_context"`, and, with a server, `"device"`, `"fallback"` and `"route_id"` | Recognition target for the following session. `server` defaults to port 8031 and path `/v1`, and may fall back to `/inference`; `url` is used as given. |
| `{"op":"capture","on":true}` / `{"op":"capture","on":false}` | Start or resume capture, or pause it. Pausing ends the phrase being spoken, which is still recognized. |
| `{"op":"prompt","id":N,"text":"…"}` | The prompt for phrase N, sent in answer to `ready`: the profile's script prompt, then the context, at most 200 code points in all. |
| `{"op":"cancel"}` | Stop capture and drop every pending phrase. The helper answers `cancelled`. |
| `{"op":"test"}`, optionally with `"server"` or `"url"`, `"model"` and `"language"` | Send half a second of silence to the configured target, or to the one given, such as an address not yet applied; phrases still waiting keep the configured target. |
| `{"op":"download","model":M,"directory":"…"}` / `{"op":"download-cancel"}` | Download missing files for Whisper format M and Nano into that absolute directory, or stop the download. |
| `{"op":"alive"}` | Sent every 0.25 s while capturing, while phrases or a Test are pending, and for 5 s after. Without one for 2 s while it captures or has phrases, the helper stops capture and drops pending phrases. Idle, neither process wakes for it. |

Helper to keyboard:

| Packet | Meaning |
| --- | --- |
| `{"op":"level","value":0…255}` | Speech level for the mic bars, at most 15 times a second while capturing. |
| `{"op":"route","id":N,"until":T}` | For capture route N, skip the server until monotonic time T in seconds. Zero means the server is eligible now. The helper reports this at configuration and on changes. The keyboard expires the indicator even without another phrase. |
| `{"op":"phrase","id":N}` | A phrase started. |
| `{"op":"ready","id":N,"hint":"…","restricted":false,"unspaced":false,"turkic":false}` | The keyboard replies with the original profile hint and, when permitted, current context. The captured spacing and Turkic casing rules apply to live words and the final result. A shell-selected server can only receive the hint. |
| `{"op":"partial","id":N,"text":"…"}` | Server preview for live words. The final result supplies the remaining text. |
| `{"op":"text","id":N,"text":"…"}` | Cleaned text for phrase N, with `"device":true` when the fallback recognized it on the Frame. |
| `{"op":"dropped","id":N,"reason":R}` | Phrase N produced nothing usable: `empty`, `invalid` or `too-long`. |
| `{"op":"capture","on":false,"reason":R}` | Capture stopped by itself: `silence` after 60 s without speech, or an error code. |
| `{"op":"error","reason":R}` | A fixed error code. Capture stops and pending phrases are dropped. |
| `{"op":"paused"}` | The answer to `capture` off. Every phrase spoken before the pause has been announced, so Send can wait for exactly those. |
| `{"op":"microphone","unfiltered":true}` | Capture records the microphone in front of SteamOS's voice filters while they are running, so game sound may be picked up. `false` follows when they stop during capture. |
| `{"op":"cancelled"}` | The answer to `cancel`. The keyboard ignores every capture packet sent before it, such as a phrase that started just before the cancel arrived. |
| `{"op":"test","ok":true}` / `{"op":"test","ok":false,"reason":R}` | The Test result. |
| `{"op":"download","state":S,…}` | Download state: `progress` with `done` and `total` bytes, at most once per percent; `quantizing`; `ready`; or `failed` with a reason. |

Error codes: `no-microphone`, `capture-stopped`, `not-configured`, `unreachable`, `timeout` (server), `model-missing`, `device-failed`, `device-timeout` (including local fallback), `server-error`, `bad-reply`, `key-rejected`, `rate-limited`, `backlog-full`, `keyboard-stalled`, `invalid-command`.

- **Timing.** Phrase detection counts samples, so a test recorder can stream a recording at full speed. The helper uses monotonic time for watchdogs, request limits, retry intervals and idle unloading.
- **Backlog:** at most 8 phrases and 120 s of audio wait for recognition. Beyond that, the helper reports `backlog-full`.
- **Shutdown:** the helper exits on socket end-of-file, `SIGTERM` or a stall, and stops `pw-record` first. If the helper is killed, `pw-record` dies on its next write to the closed pipe.

## Credit

The helper process, `pw-record` capture, transcript cleanup and repetition guard follow the dictation pull request by amirhh00 and adepssimius (`TaiKeid/steam-frame-full-keyboard#2`). That pull request vendored whisper.cpp and ggml into the repository and ran them on the Frame, and is not merged; its ideas are reimplemented on the current code.
