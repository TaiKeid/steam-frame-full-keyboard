# Architecture

Full Keyboard uses the same keyboard, settings and renderer on Steam Frame and on a Linux PC. The headset connects to Gamescope and the optional [native replacement bridge](native-replacement.md). The [PC app](pc-linux.md) connects to SteamVR Desktop and the KDE keyboard portal. Each runtime owns its input connection and tracking space.

On Steam Frame a fresh installation offers replacement by default. Without saved settings the keyboard leaves Steam's keyboard in place. The bridge preserves the original typing target and can restore native presentation independently of the renderer.

## Components

| Component | Responsibility | Implementation |
| --- | --- | --- |
| Configuration | Profile discovery, validation, selection, reload and persistence | Runtime JSON catalog with compiled fallback |
| Layout model | Physical key IDs, bounds, fallback labels and actions | File-defined geometry |
| Language model | Keymap, modifier-level legends, shaping and backend compatibility | Language profiles and XKB legends |
| Key state | Pointer capture, key transitions, modifiers, repeat and cancellation | C++20, independent of renderer/backend |
| Renderer | Draw key faces/sides/legends and animations | Cairo/Pango |
| VR panel | Own overlay, pose, size, pointer events and texture submission | OpenVR + Vulkan |
| VR lifecycle | Coordinate presentation, routing, cancellation and readiness | Host-testable `VrLifecycle` with runtime effect callbacks |
| Input backend | Translate physical actions into press/release events | Gamescope Unicode characters plus native libei controls; physical uinput remains available |

## Linux PC and Steam Frame

### SteamVR Desktop

`src/pc/main.cpp` owns the status window, single-instance launch, system tray and session loop. It can load settings before SteamVR starts. The same executable starts a separate background guard in `src/pc/guard.cpp` over a private socket pair. A second user launch raises the PC window. The headset's relaunch-to-recenter behavior is separate.

`src/pc/desktop_view.hpp` accepts the visible, selected Desktop tab. Steam Frame can also display Desktop in a separate streamed window while SteamVR reports the dashboard closed. That window must have the Desktop overlay handle, dashboard-tab transform and keyboard control. Neither path starts desktop video capture.

`DesktopSession` handles fresh keyboard requests for that Desktop handle. The guard checks for competing requests, hides the stock keyboard, waits for the close event and verifies both native panels are hidden. The renderer must acknowledge the request and show its panel. On failure or explicit fallback the guard attempts to restore the original keyboard only on the same selected Desktop. OpenVR's hide call has no target argument, so another request can still arrive between the final check and that call. Steam Search and other VR keyboard owners retain their native path.

### PC typing and settings

`src/pc/desktop_input.cpp` delivers input through the keyboard-only RemoteDesktop portal. `keyboard_portal.cpp` owns permission and restoration. KWin supplies focus changes and application IDs. `kwin_text_input.cpp` checks text input support for Automatic. `unicode_mode.cpp` stores per-app choices in the PC configuration directory. Clipboard paste requires an explicit override. A change of focus cancels queued input and releases held keys. Neither the renderer nor the settings window sends keys.

The monitor and VR settings views share an in-memory draft in the PC process. Opening one view does not open the other. Applying or cancelling closes both. This is independent of peer sync. The PC window owns pairing controls and immediate typing-method overrides.

### Pairing, handoff and Remote Play

`src/settings_sync.cpp` connects the native app to `sync/keyboard_sync.py`. Pairing starts in the PC window and uses a code from the standalone Steam Frame window. The worker remembers peers and verifies the active stream before exchanging [shared preferences and profiles](pc-linux.md#sync-with-steam-frame). The explicit first copy selects the source. Later sync uses the latest saved revision. A device keeps local app assignments and executable Run actions. Shared references contain labels and ownership information.

`DashboardAnchor::update_pc` maps Desktop and Steam to a common mount. Their visible bottom edges can differ. When no continuous bar is available, the first tab switch measures the vertical separation along the tab's up axis. `DashboardHandoff` allows 150 ms for the selected tab to reappear before transferring ownership. This delay never gates input safety checks.

`PanelHandoff` exchanges size, curvature and relative transforms. On first contact it estimates the Steam Frame bar from the viewer and bar offsets, aligns its centerline and heading with the PC dashboard, then applies the original keyboard offset. The calibration belongs to the active PC session. A cached bar-relative position lets Steam Frame restore the keyboard after an abrupt disconnect. A viewer-relative fallback covers older peers and scenes without a visible dashboard. Neither peer imports an absolute headset or room pose.

For a paired flatscreen Steam Remote Play stream, `src/companion.cpp` handles input, focus changes, shortcut selection and acknowledgments. The PC verifies the active host and target before accepting input. Only the active PC can resolve and run its own commands. If the connection ends, Steam Frame returns to the ordinary [streaming path](streamed-games.md). The companion connection carries no settings copy.

## Rendering choice

Cairo/Pango draw into a CPU image, and the vendored Vulkan texture transport keeps a persistent OpenVR-compatible texture. Provenance and licenses are recorded in [third-party sources](../third_party/README.md).

The renderer draws an image, then updates the GPU texture. The compositor reuses the submitted texture between updates. Short press animations need a bounded redraw loop; idle keys do not require a continuous CPU paint loop. The VR event loop targets a 16.667 ms period while visible and worn, including its processing time, and 250 ms while hidden or while the headset is off. A changed replacement session wakes the hidden sleep early so native-close confirmation does not consume another idle period. Identical helper replies keep the original sleep deadline without renewing render-loop progress. Background startup prepares the hidden texture before advertising takeover readiness. It reads the dashboard pose every visible iteration; hidden tracking retries remain limited to 4 Hz. Hidden panels skip native controller-component queries. Stationary, fully aligned panels skip transform updates. These intervals control polling, not compositor presentation; SteamVR presents the existing texture independently.

`VrLifecycle` combines the existing replacement-presentation and tracking policies.
It orders cancellation before route changes, isolates dismissed/fallback requests,
retains pending shows and reports readiness only from runtime observations. The
OpenVR shell supplies effects for App input, overlay presentation and device
cancellation. Geometry, rendering, raw pointer events and independent watchdogs
stay outside the coordinator. [Lifecycle requirements](vr-lifecycle.md) define
private-receiver acceptance scenarios, including actual App holds, queued text
and two-controller ownership. Host tests do not establish physical VR behavior.

`HeadsetInputGuard` detects headset standby and system suspend from the difference
between boot and monotonic clocks. It cancels held input and producers before
dispatching resumed pointer events. Standby and the first wake frame block
delivery, so stale queued presses cannot restart a pre-sleep hold. Normal fresh
input resumes on the following frame; local dictation drafts remain available.

The native overlay mouse gate follows logical visibility and pointer ownership
separately from the typing target. Main and corner overlays use input method
None while hidden, sleep-blocked, scene-driven (unless the passthrough pointer
types into a stream from a PC) or forwarded. Sleep and wake
quarantine force that state into SteamVR, even if a local cache already says it
was applied. Mouse input is restored only after fresh presentation. Each handle
caches only successful SDK updates; steady-state frames make no redundant calls.

The image is retained between paints. Hover/press/release updates clear and redraw only damaged key regions, including overlapping neighboring ink in the original drawing order. Cairo recording surfaces measure ink bounds when the visual model changes; the bounds cover the entire press travel and include text outside the face rectangle. The measurements are kept for the last four legend states (modifiers, Caps, Num, a locked Shift) and taken again only when something keys are drawn from changes (layout, theme, language, labels, disabled keys, flick states, numpad, placement, Settings), so a status, a tooltip or a Shift tap back to a state seen before measures nothing; the mic key and a key being pulled are measured each time. Profile snapshots compare values rather than pointer addresses so Reload cannot reuse stale geometry. Modifier/lock legends, composition/candidates, settings, status, and profile changes use full redraws. A key's body at rest (side, face and edge light) is drawn once per shape, fill and tone into a shared image and copied; its legend is drawn over it, and a pressed, lit or pulled key draws its body as before. Every key is placed at whole pixels, moved by less than half a pixel, so a shared body looks the same wherever the layout's scale puts a key and lines up with its legend. The bodies (about 0.6 MB on the full US layout) are dropped when the theme or the keys' scale changes and when the panel hides. The edge light is one stroke whose gradient fades the light out from the top and the shade in toward the foot. Pixel-comparison tests run the same interaction sequence against an always-full renderer that draws the key bodies afresh every frame. With Hover fade, a key the laser left eases back over 0.18 s in steps of 30 fps, as the mic key's bars do; themes with `edge` and a panel just hidden or shown skip it.

`PanelTexture` prefers Cairo's native premultiplied BGRA bytes on little-endian systems, using `VK_FORMAT_B8G8R8A8_UNORM` and `VROverlayFlags_IsPremultiplied`. It checks Vulkan format support and OpenVR flag acceptance, and falls back to straight RGBA conversion if setup or submission fails. Rejected native textures stay alive until VR shutdown. Uploads are partial: the renderer reports the whole-pixel rectangles each paint changed (`PanelRenderer::damage()`), and `OverlayTexture` copies only those, plus whatever changed while the other of its two images was current, so neither image goes stale. A full repaint, more than 24 areas or more than half the image goes whole. The rendering test checks that every changed pixel lies inside the reported damage. The visible 60 Hz pose loop and Graphite's 80 ms `press_duration_ms` (a 60 ms press, a 128 ms release) are unchanged.

The HTML in `design/` is a keycap design artifact only. Settings uses native card geometry rather than that older HTML toolbar. It is not an embedded browser requirement for the native app.

## Configuration and selection

Global pin, Num Lock and numpad visibility preferences live beside the active selection and favorites. Hidden numpad keys are excluded from painting and hit testing. The remaining geometry keeps its full-size scale, centered in a narrower case. The fixed texture and saved dashboard anchor remain centered, with transparent side space excluded by the OpenVR intersection mask. The reading line and candidates fit the narrower case; settings cards use the full case width.

[Configuration](configuration.md) defines independent layout, language and theme profiles. Native rendering consumes the selected model, not hardcoded US keys or graphite colors. The VR settings panel uses the same catalog and validation as the host preview. Prepare a complete candidate before activation, release keys using the old mapping, and atomically replace geometry and hit regions. Persist the selection only after successful activation.

The language model validates required physical keys. The normal Frame path composes characters locally and sends Unicode. Only physical uinput and external JIS use an explicit `--target-language` declaration. Derived legends must match the symbols actually delivered. Locale names alone do not establish language support. Keep IME/composition and UI translation separate from physical key geometry.

The bundled profiles, interface languages and emoji table are zlib-compressed in the binary (`src/bundled.cpp`) and unzipped when used: profiles at load, as before; of the interface languages only English and the one in use, picked from small uncompressed heads; the emoji table when the picker first needs it. Files in the data and config folders still override them.

Settings geometry and scrolling live in `SettingsUi`. App supplies data-defined cards for Languages and Layouts, General, Typing, Dictation and Integration, plus a Debug card in builds with [debug mode](building.md#debug-mode), whose switches are never saved; the same model accepts extra cards and fields in tests. Card and field clips are shared with control hit testing. An open dropdown owns clicks and scroll input; outside dismissal consumes its click. Scroll changes invalidate pressed controls, and cancellation clears scrollbar ownership and menus.

Pointer targets distinguish keyboard keys from UI controls. Their hover sets are also separate in the renderer, so a custom key ID can match a control ID without activating or highlighting that control. A control press activates only when released over the same control target.

With **Extended key collision** on, the renderer hit-tests keys by `key_areas()` (`src/key_areas.cpp`) instead of their bounds: each key grows into the gaps it shares with its neighbors, up to half of each, where a gap is at most half again the layout's usual gap; wider gaps between blocks stay empty, areas never overlap, and hidden keys take none. App caches the areas per layout and set of hidden keys. The Japanese flick layout's kana and digit pages keep their gaps. Swipe typing uses its own reach (`SwipeKeyboard::reach`), half the gap to each neighboring letter, so a swipe can start between letters. The Debug card's Display key collision outlines the areas.

Controls carry typed actions with candidate indices or selected profile IDs as
payloads. A press captures that action alongside its visual identity; release
dispatches it without parsing an ID string. `Options` uses enums for operation
and input backend, with textual names confined to command-line parsing.

The logical case is at most 1600 x 600. Every layout's case ends as far under its keys, so a full-size layout's is 572 tall, as is Settings', and the flick layout's 535; the rest of the 600 stays transparent. Cairo and the Vulkan upload include 200 transparent pixels above and below it so five-row dropdowns can escape the case. Preview and OpenVR events convert texture coordinates back to case coordinates. The symmetric margins preserve the case center, physical width and dashboard placement math. OpenVR intersection masks admit the case plus the open dropdown, the flick preview and the shortcut bar's plates and menu above the case (`laser_areas`), excluding unused transparent margins. Under Background Disabled they admit only the key groups and controls (`laser_areas`), and the whole case while a press goes on; the mask is sent with each submitted frame and also, unpainted, on the frame the whole case starts or stops taking the laser (`App::take_mask_change`), since a canceled release draws nothing. The passthrough pointer accepts the same areas, the ones the last mask was built from: its input view has no emoji grid to build them from. PNG exports include a visible movement line below the case; popup captures include both margins.

The saved main keyboard owns the theme and the start of the cycle. With **Remember last language** enabled, only a successful toolbar switch records a separate pair. Startup resolves the main pair independently of the restored pair so Settings can repair a missing profile without promoting a favorite. If the remembered keyboard is unavailable, startup falls back to the main keyboard and retains the preference for another launch. Field hints overlay the typing selection until the context ends or an explicit choice supersedes them. Pin, theme and unrelated preference writes never infer a typing choice from the displayed keyboard.

For Pinyin and Zhuyin, App keeps track of whether the first model load belongs to a startup restore or a toolbar switch. A successful toolbar load saves the pair. A failed restore drops queued conversion input before returning to the main keyboard. A temporary field hint can delay the check. Reload preserves it when the same pair and input method are still selected and the saved preference is unchanged.

Favorites, called additional languages in the UI, use layout/language identity. `app_languages.cpp` holds their popup; the list stays pending, without the main pair, until Apply. App keeps the saved default separate from the current runtime selection so cycling and immediate pin saves do not overwrite it. Apply and save persists profiles, favorites and pin state atomically while preserving unknown top-level fields. Profile preparation happens before input cancellation or active-state changes. The optional `use_drag_to_move` preference defaults to false. In that mode a white line below the case starts movement with the laser trigger. Enabling it selects the existing grip movement and hides the line. The line shares the panel texture and has its own fixed intersection-mask rectangle. Its idle color is native `#3d4450`; hover/capture interpolates to white and 1.1 times the width over 80 ms using CSS ease-out. The renderer schedules paints only until that transition completes, including when settings is open. The larger stroke remains inside the same padded hit region. Capture belongs to one tracked head/controller device and cursor; mouse-up, tracking loss, dashboard hiding and focus changes release it. Frame trigger- and bumper-component samples also recover a release missed by pointer events; the dashboard laser clicks on either, and the further of the two counts. After observing a held press, release is detected immediately. If a quick click ends before the first physical poll, `TriggerReleaseGuard` allows 150 ms for stale initial samples, then requires 50 ms of consecutive released samples. Missing/invalid data or a gap over 100 ms restarts that released-sample window. Every new capture resets the guard; AUX and grip movement retain their separate release paths. Pin gates both movement methods and removes the line in the VR layer; dashboard following continues through the existing placement path.

Preference snapshots go to a dedicated `SettingsWriter` worker. Atomic file writes and fsync never run during key-down or pin clicks. One writer preserves ordering and coalesces pending snapshots to the newest state; completion errors return to App during its normal tick. Shutdown drains the final write after key cleanup. Reload defers to a later tick while writes or startup reconciliation are pending, keeping the VR loop running. Repeated requests coalesce, and any newer saves also finish before Reload reads configuration, so an older save cannot overwrite the reloaded file later. Profile preparation still runs on App's thread once storage is idle. Deferred preparation failures return through the normal UI status without automatic retries; save failures remain visible.

The VR writer commits replacement/startup flags only after unit configuration succeeds. A unit failure saves the other snapshot fields while preserving the two prior saved flags, and returns a startup warning separately from storage errors. A JSON write failure still rolls the unit transaction back and reports unsaved preferences. Reconciliation remains a separate operation that never writes JSON. Streaming support's drop-in for Steam's user service is set up after that save, from the replacement and streaming flags as saved; if that fails, `streaming_support` is written back to its prior value and a separate warning says why (`StreamingSupportWarning`).

VR startup queues one reconciliation of valid saved startup preferences on that worker. This refreshes owned service templates after an update without requiring Apply or Reload. Matching files skip manager reload; malformed settings preserve the existing unit. The same reconciliation writes or removes Streaming support's drop-in, and gives a Steam that already carries its variable this release's checked library. Previews never configure startup.

Deliberate VR exits return 0 for manual launches and 3 for boot launches or processes carrying `FRAMEKEYBOARD_SERVICE`. The boot flag covers older units without the marker; the inherited marker covers service-managed update successors that omit the boot flag. Runtime shutdown and watchdog SIGTERM remain eligible for service restart.

`UpdateStartup` recognizes an update launch from a valid inherited acknowledgement socket before consuming the descriptor environment. The user started that update, so the successor always returns. With replacement on it starts hidden and the VR loop reveals it: taking over Steam's handed-back keyboard shows it, and otherwise `VrLifecycle::Frame::reveal` shows it once the bridge reports no keyboard open, or after 5 seconds without a bridge. Showing it while Steam's keyboard was still up left it unseen in the headset. Without replacement it opens at once; `--autostart` and hosted mode start hidden. Prepared-update shutdown uses the default stop, which restores native for the retained request so the successor can adopt it. The bridge still accepts an explicit `restore:false` stop, which disposes without restoration and cancels the exact-overlay guard; the app no longer sends it. Default stop and EOF restore native. The helper drops queued input before applying the stop disposition, and the replacement destructor waits for helper cleanup before update activation. Any update launch, service-managed or manual, also arms `NativeReplacement::adopt_update_handoff()` for 30 seconds. Helpers spawned in that window receive `--adopt-open`, which installs the Steam bridge with a 3-second adoption window, until one of them becomes available: a first start that fails, such as an install timeout under startup load, leaves the adoption to its retry. Within the bridge's window, a native session that was open at install, or that opens before the lease, stays adoptable until the first ready frame and is then taken over like a fresh request. Steam reports no session identity, so a retry adopts the keyboard open at its install: the handed-back one, or one opened while waiting for Full Keyboard to return. The flag is cleared once a helper is available, so later restarts never adopt.

## Input and focus

`OutputController` owns the enabled gate, ordered output queue, delivered-key
references, text retry buffer and repeat scheduling. `KeyboardState` retains
pointer captures, visual state and sticky modifier interpretation. Each accepted
native press snapshots its chord; Unicode presses snapshot the composed text.
A held or locked Ctrl, Alt or Super also goes down as a direct hold of its own
ahead of the first chord that uses it and stays down until let go or unlocked,
so chords between share it; Shift and AltGr, which pick characters, go down only
with each chord. A sticky modifier locks after 0.5 s held unused
(`lock_timing`) or on a double tap within 0.3 s; one that a key uses before
it is let go was a slow chord, and turns back into a hold. A tap on a locked key ends every lock and lets kept-down
modifiers up.
Text never goes out while a key is down, so the output queue lets such a
kept-down modifier up ahead of a text commit (a key a hand holds still makes
text wait), and the next chord that uses it presses it again. Cut, Copy and
Paste keep a kept-down Ctrl, which their chords hold anyway, and let any other
kept-down modifier up for themselves.
Up to 32 output entries can wait for delivery, with at most 32 Unicode characters
per text entry. A longer composition, up to 1,024 code points, is admitted as a
whole batch or refused without changing the queue. Once admitted, the output
controller owns every unsent chunk and any failure retry; the composer clears
its copy. Chunks wait at least 120 ms after the prior text completes, including
text before the batch. The final chunk leaves the same settling interval before
later queued input. Native releases bypass that interval. This lets the pinned
Gamescope temporary keymap's 100 ms reset occur between chunks without blocking
the VR loop. Ordinary short-only typing keeps its existing timing. Settling ticks
do not request redundant redraws. Accepted queued keys receive the normal pressed
visual and haptic.
Two ways end input. `App::cancel()` also abandons queued and in-flight output,
for a target that is gone: hiding, a target or route change, transport loss,
sleep and shutdown. `App::release_input()` keeps it, for a change that keeps
the target: dashboard/passthrough or forwarded pointer switches, moving and
resizing, Pin, Recenter, Settings, the emoji picker, dictation's editor, the
swipe switch and profile changes. It releases every hold as if each pointer
let go, so accepted text and taps still arrive in order: a tap or flick that
types on release types then. A swipe still being drawn and a held ↶ are
dropped. A press also first types what the other hand holds, before the mic,
Esc or Enter's retry acts on it.
A kept target is checked, not assumed: each run of queued output belongs to
Gamescope's focused window when it began (`KeySink::focused_window`, which the
libei backend reads from its desktop focus watcher without blocking). If
another window takes focus mid-run, by a click or a dashboard close, or focus
becomes unknown, `OutputController` cancels the text in flight and fails the
run: the unacknowledged rest waits for an explicit retry, which, like any new
run, belongs to the window focused then. Send and Type as I speak keep their
window across pieces and phrases. Steam fields and the shell's sink name no
window and keep their request and context checks.

When the dashboard takes the keys or a field closes, Type as I speak stops
capture and retains undelivered dictation before cancelling the output queue.
Only speech is retained for a new destination. A pending Gamescope sync can
still confirm the last sent unit after cancellation, without keeping the
transport’s copy of the text alive. Enter in a valid field queues the remaining
speech ahead of any later recognition results. Esc discards it.
Releases do not require queue space. A queued click sends a balanced down/up;
already-delivered keys release immediately, including while another result waits.
Repeats begin only after initial delivery completes and never catch up after a stall.

A held repeating key, such as Backspace or an arrow, or a held Backspace or
arrow in the dictation editor or the server address popup, stays down when its laser drifts off the panel, from the press
on, so the user can hold it while watching the text. Waiting for the first
repeat was tried and dropped: holding from the press worked as well (owner,
2026-10-26). SteamVR sends no button event away from our
overlay, so the VR loop reads that Frame controller's trigger component, as a
panel drag does, and releases the key when the trigger lets go, when it comes
back over the panel and is released there, or after 30 s. Each hand's hold is
tracked on its own (`OffPanelHolds`), so two held keys each end with their own
trigger. A controller whose
trigger cannot be read releases the key on leaving, as before. The passthrough
pointer reads its triggers anyway and needs nothing extra.

The controller consumes text and native-control results before advancing to the
next entry. Steam named controls acknowledge delivery through the helper; local
native controls complete when submitted to libei/uinput. Physical holds must end
before a following Unicode commit. A failure stops the queue and releases delivered
holds. The failed text and consecutive queued text before the first native action
remain for one explicit Enter retry, in transport-sized chunks. Native actions and
text after that boundary are discarded with a status, so a discarded Tab or Enter
cannot join text intended for separate fields. A synchronous preedit rejection
leaves the original editor responsible for its unchanged preedit for a single
short commit. An admitted long batch instead retains its failed suffix in the
output controller, even if the first chunk is rejected synchronously. Failure
retries keep their pacing. Cancellation still discards queued and retry text on
hide, transport interruption or an observed target/context change; no old batch
is replayed into a later context.

App types all text through one `TextOutput`: text key presses, Japanese, flick
and Chinese/Korean commits, swipe taps, swiped words, alternatives and emoji.
`OutputController` implements it, so by default text joins the ordered queue.
A local editor can take its place, and tests inject a recorder through
`Options::text_output`. Admission, retry and status stay with
`OutputController`, and native presses still go from `KeyboardState` to it.

Cancellation, hide, input reset and observed target/request or route changes clear
queued output and retries before another session can receive input. A late result
cannot advance the new session. An unowned Wayland ordering barrier left by
cancellation still rejects output presses with a compositor-wait status; local
locks and preedit edits remain available. Transport-specific protocol state and
device cleanup stay in the sinks. No queue state is persisted or logged.

The installed launcher uses the pinned libei client through the running Gamescope socket. The client is compiled into the app because SteamOS libei 1.4.1 can crash on an aborted negotiation; system libraries remain untouched. A keyboard seat is bound, output starts only after device resume, and a pause or removed device clears held state. Resuming or receiving a replacement keyboard can restore typing. Disconnected native and Unicode sockets reconnect in the background with a 1-second delay doubling up to 30 seconds, without replaying old holds or text. While waiting, App reports "Keyboard paused or disconnected". An interruption flag survives a pause/resume pair within one dispatch, and blocks backend output until the app clears its old UI holds. Connection state is tracked even while the dashboard disables typing. Existing evdev key mapping is shared with uinput; compositor repeat replaces synthetic EV_KEY repeat in the libei path. Development previews remain input-disabled. Apply/Reload releases held keys and restores typing only for a live backend, available text transport and an explicitly enabled launch. Physical-only modes additionally check their target declaration; no pause/resume button is needed.

Use logical names such as `Enter`, `ControlLeft`, `KeyC`, and `NumpadEnter`. Every backend owns its mapping. Steam key-state values are not Linux evdev values. The native keyboard must not use Steam's contextual Enter callback for its dedicated Enter action.

uinput follows the compositor's input routing; it does not address a chosen window. A target overlay ID does not prove keyboard focus. Preserve focus while interacting with the panel and verify delivery in KDE and the outer floating-window session separately.

Cut, Copy and Paste are shortcut actions: Ctrl+X, Ctrl+C and Ctrl+V, or a terminal's own keys. `DesktopFocus` reads the focused process's program name once per newly focused process, on its own thread, and keeps only its kind; while SteamOS's Desktop has the focus, `DesktopTerminal` has the Desktop's KWin report its active app ID through a session-only script instead (`terminal_edit_keys`: standard, Ctrl+Shift, Ctrl+Alt, or selection-only for xterm). `KeySink::edit_keys()` reports it; a Steam field, a stream from a PC and the shell's text sink report standard. App combines it with a shell's `terminal` hint, picks the chord (`edit_chord`) when the key goes down, and hands `KeyboardState::down` its modifiers, so the release matches the press whatever focus does meanwhile. A selection-only terminal gets a local press that sends nothing. Dictation's paste paths take the same Paste chord, and type into a terminal without one; `EiSink`'s Desktop paste applies the hint. Cut sends nothing in terminals; App shows a shortcut key whose chord sends nothing disabled (Cut in a terminal, all three in xterm). Nothing reads passwords, clipboard contents, window titles or accessibility data; see [terminal edit keys](terminal-edit-keys-design.md). Clipboard sharing across sessions is a separate requirement.

## Packaging and failure cleanup

Releases live under `~/.local/share/framekeyboard/releases`, with a `current` symlink and a launcher in `~/.local/bin`. Config lives under `~/.config/framekeyboard`. A fresh manual install uses the [installer](installer.md) defaults, including startup with replacement. The script skips setup with `--no-defaults` or when an installation or saved settings already exist. The explicit Start with SteamOS option maintains a user-local session unit on the preference worker. It launches hidden replacement only when both saved options are on; independent fallback and update helpers survive main-process handoff. The user manager is reloaded with `systemctl --user daemon-reload`, or, when that can't reach it, through the manager's D-Bus `Reload` method on the main session bus at `/run/user/<uid>/bus`. SteamOS's Desktop gives the apps started in it a runtime directory and bus of their own, where `systemctl` finds no manager. Streaming support, while on, adds a drop-in for Steam's user service (`~/.config/systemd/user/steam.service.d/50-framekeyboard-stream.conf`) that runs the release's gate, `lib/framekeyboard/framekeyboard-stream-gate`, before each Steam start; turning it off, the installer's Uninstall and `uninstall.sh` remove it ([streamed games](streamed-games.md#through-steams-own-streaming-streaming-support)). No kernel module or Steam patch is installed.

Production replacement stages a unique new directory, including for a same-version
reinstall, and atomically switches `current`. `install.sh` holds the instance lock
through activation and cleanup, then releases it before starting the service. The shell holds the installation lock through setup. `install.sh` and the updater
share root/name-bound production markers and conservative deletion checks. Only the
replaced marked release is removed, never `current`, development deployments or
unmarked historical releases. In-app updates retain the old release and settings
snapshot through startup probation and service adoption; success removes them,
while failure restores the old release. Cleanup errors cannot roll back a confirmed
app. No permanent `previous` link is maintained; manual rollback reinstalls an older
package. Failed-update preference snapshots remain available for recovery.

Every held key has a cancellation path. Disconnect, focus loss, hiding, close, and drag capture release input. Overlapping controller presses share backend key references, including lock-key toggles. After a drag timeout or tracking loss, cleanup clears the application's dragging state even if the motion tracker already stopped. Cleanup is idempotent.

Optional replacement uses independent readiness leases and watchdogs to restore the stock keyboard. Per-user instance IPC accepts only a recenter or quit request, not arbitrary input or text.

## Instance ownership and placement

VR launches acquire `VrInstance` before touching OpenVR. A later launch connects to the owner's private local socket, sends only a recenter request, waits for acknowledgment, and exits. The render loop handles requests on its own thread; it releases keys, returns to the keyboard view, resets placement beneath the current dashboard, and shows its own overlay. This avoids duplicate overlay keys and avoids reassigning SteamVR's generated application PID through a second VR connection. The same socket takes `quit-v1`, which a shell's hosted launch sends once to replace a running keyboard; a hosted owner answers a recenter with `hosted`, so a plain launch leaves it alone (see [shell integration](integration.md#running-instances)).

`PanelPlacement` contains pure transform math with no VR calls. Its initial width is 0.95 m; recenter keeps the chosen width and applies a 50-degree backward pitch from upright, independent of headset pitch/roll. Recenter reads the live bottom center of `valve.steam.gamepadui.main` through `GetTransformForOverlayCoordinates`, normalizes its scaled basis, and puts the keyboard's top edge 6 cm below it with its center 24 cm toward the viewer. The hidden stock keyboard is deliberately ignored because its transform can lag behind dashboard movement. If the dashboard pose is unavailable, placement falls back to 0.85 m ahead and 0.65 m below the headset. While visible, dashboard movement updates the panel's relative pose at a target 60 Hz without repainting the texture. During a grab the hand owns the pose and updates its offset. The last dashboard anchor is saved with placement, so close/reopen follows subsequent dashboard movement. `PanelPlacement` stores the world transform directly; only recenter constructs a default rotation. Resizing uses corner resizers (`resizer.cpp`): small separate overlays centered on the case's bottom corners, so fading never repaints the keyboard texture. Like Steam's window corners, each bracket is concentric with the case's rounded corner a few millimeters out; the radius scales with the panel, so the image is redrawn when it changes. Intersection masks cover only the three quadrants outside the case, keeping corner keys reachable. Both hands' rays count for both corners, plus the head cursor while it is the primary dashboard pointer. A resizer fades in when a ray's perpendicular distance to its bracket drops below 5 cm and out once it exceeds 7 cm, measured from the ray rather than a pointer on the panel surface; the gap keeps tremor from toggling it, and a faded-out resizer is hidden. Pinning hides both. A trigger press on a resizer captures that laser like the movement line. `PanelResize` intersects the ray with the plane captured at the press and projects the hit onto the line from the panel center through the grab point, so the dragged corner follows the laser while the center stays fixed, within 45 cm to 2 m. The loop checks compositor visibility independently of its cached state. Tracking loss clears held keys; a valid pose after a brief loss restores visibility without moving the panel. Tracking-origin reset events still request recentering. `placement_store.cpp` validates and atomically persists the standing-space transform, width and tracking-universe ID on orderly shutdown. A cold launch restores the saved placement once tracking is valid. A different known universe recenters the pose while preserving saved width. An invalid file falls back to defaults. Legacy placement files without a dashboard anchor retain their world-space pose until reset. This is not a cross-room spatial anchor.

`IsDashboardVisible` gates both rendering and interaction. The loop checks it before pointer events and before repeat, releases held keys before disabling `OutputController`, cancels preedit/grabs and drains hidden pointer events. The gate also covers Apply, Reload and relaunch, so they cannot enable hidden output. The overlay does not set `MakeOverlaysInteractiveIfVisible`; it relies on dashboard interaction only and cannot deliberately claim scene inputs after closure. No active-VR-app backend is provided, so by default the panel remains hidden outside the dashboard.

The passthrough toggle (Stay open over apps), saved as `passthrough`, treats the panel as presentable while the dashboard is closed: the same gate then means "dashboard visible or passthrough on" for presentation, tracking samples, repeat and readiness. Leaving the dashboard sets the overlay's input method to none, so SteamVR never routes the laser to it or suspends scene input on its behalf, except while the passthrough pointer types into a stream from a PC, when the panel keeps mouse input (see [nested desktops](#nested-desktops)). A passthrough pointer reads each Frame controller's pose and its `tip`, `trigger` and `bumper` render components, intersects the ray with the displayed panel pose (`panel_ray_hit`), applies the intersection-mask areas, and feeds the same move/down/up handlers as overlay mouse events. Its trigger thresholds are 70% and 40% of the component's measured travel, and a pressed bumper counts as a full pull, since the dashboard laser clicks on it too; it requires a released sample before the first press, and a lost sample cancels instead of releasing. Each hand's cursor is a separate 12 mm overlay, so moving it never repaints the panel. A trigger pulled with a ray outside the accepted areas, including by a hand that never pointed at the panel, cancels that pointer like SteamVR's focus leave, before any key from the same sample batch: the click may have moved the app's cursor, so swipe suggestions must no longer replace text. A ray that leaves the panel with its trigger at rest only ends its hover; it leaves once its trigger rises 1° above the lowest angle seen off the keys, or the other hand's trigger does there. In the dashboard a Frame controller's trigger is watched the same way after SteamVR's focus leave while swipe or typing state exists (`holds_typing_state()`, which includes ↶, the follow-up offers and the Japanese pair), and the watch also ends when the other hand becomes the dashboard pointer. A ray off the panel that meets a visible Gamescope window overlay (`WindowOverlays::pointed`, OpenVR's `ComputeOverlayIntersection`) shows `WindowLaser`, a transparent 1×1 overlay 100 m below the floor with mouse input and `MakeOverlaysInteractiveIfVisible`; while it is visible SteamVR runs its system-wide laser, as for Steam's keyboard over games, so the trigger clicks that window and Gamescope moves focus to it. While it shows, a ray up to 40 cm below a window keeps it too: SteamVR draws the pinned window's controls there itself, with no overlay another app can find (Steam's `valve.steam.gamepadui.floatingfooter` stays invisible). It hides 0.3 s after the ray leaves, and at once when passthrough ends. A hand that turns passthrough off ends the batch, so the other hand cannot type before the panel closes. Dashboard and passthrough pointers never share a press: every switch releases held keys and clears pointers while keeping composition. Output still goes to the Gamescope keyboard focus through libei, or to the replacement bridge's current request; local-app requests from pinned windows can now be acknowledged with the dashboard closed. `PassthroughRequests` turns passthrough on for such a request (replacement enabled, available, open, local or a stream from a PC, dashboard closed) once per request number, before presentation, so it is acknowledged within the request deadline. The handled number is forgotten once no request is open, because the bridge numbers requests from 1 again after Steam's UI reloads. Passthrough turned on this way stays on after the request ends; this is accepted behavior. Turning passthrough off with the dashboard closed dismisses an open replacement request like X; otherwise Steam would still count it as open and treat the next button press as closing it. Games streamed from the PC are left to Steam's keyboard unless Streaming support is on ([streams from a PC](#nested-desktops)); see [streamed games](streamed-games.md).

The saved **Focus mode** toggle feeds the same `ReplacementPresentation` hold as dictation's editor. `VrLifecycle` arms it only once the panel has been visible, and X, native fallback, the stall watchdog and the native keyboard button disarm it until the panel is shown again, so a dismissed or handed-back request never reopens. The bridge's `steam` flag, set while Steam's keyboard serves a request the bridge left native, such as a web page's field, also disarms it, and both holds give way to that keyboard while it is up. Losing the helper during a request does the same, since its cleanup gives that field back to Steam's keyboard. The bridge's `button-toggle` and `button-summon` events reach the lifecycle through `NativeReplacement::take_button_press()`. While dictation alone holds the panel without a request, or a new request is open but not yet ours, `field_needed()` disables output at once, before that frame's pointer events, rather than letting keys reach the compositor's focused application. A Focus mode hold does not: the route falls back to local libei input to the focused application, as with replacement off. A button summon over the held panel is dismissed only after the panel acknowledges it, because the helper turns a refused dismissal into native fallback. Either button press reaches the VR loop through `take_button_close()`, which closes the panel through X's own path (`App::close_with_x()`), so a dictation hold cannot keep it up.

`DashboardFocus` and `FocusVisibility` (`include/framekeyboard/focus_visibility.hpp`) are pure logic fed by the VR loop's samples of Gamescope's focus (`DesktopFocus`, and `KeyboardFocusProbe` for the window with the keys, both in `src/desktop_focus.cpp`) and window overlays. `DashboardFocus` blocks typing while Steam's dashboard page has the keys, from a click on it until a trigger pull off the keyboard chooses an app. Each pull records what it began on: SteamVR's hover target for the dashboard pointer, or, for the other hand, the nearest window overlay, bar or page its own ray meets. A pull inside an app window lets Steam's page be left over for up to a second, and a pull on the bar waits up to two seconds; either chooses the app only once it has the keys and its window is in sight. A pull that can choose nothing leaves the other hand's waiting click alone. `FocusVisibility` drives Focus mode's out-of-sight cue from window overlay names and links learned when focus moves. See [switching inside VR](configuration.md#switching-inside-vr).

Controller line dragging and grip dragging capture a controller-to-panel transform at grab time, then composes each tracked controller pose with that fixed offset. Frame's dashboard masks modern grip actions and legacy controller-state polling. `GrabInput` instead reads the native `button_grip` render component for the known Frame controller models. A synthetic all-released controller state supplies its neutral component pose; the live component's relative rotation measures physical squeeze. `GripLatch` applies press/release hysteresis and requires a released sample after startup or a missing sample. This model-specific path must be rechecked when Valve changes controller models. It does not alter runtime input settings.

Laser hover gates a grab, and releasing grip, losing input/tracking, hiding or recentering cancels it. Only the captured controller owns movement; leaving the hover target during a drag does not release it. The UI cancels held keys and suppresses typing while dragging. The keyboard opens one OpenVR connection after checking that the VR server is already running.

`App::down` and `App::up` report accepted key press/release transitions. `App::move` reports entering a different key when that pointer is not holding a key. Only the VR layer sends feedback: 25 ms/full amplitude for press and 8 ms/0.35 amplitude for release, both at 150 Hz, 4 ms at 240 Hz/0.1 amplitude for hover. Clicks take priority over hover in the same frame. This keeps haptics out of rendering and input delivery; duplicate/rejected events, stationary hover, dragging and repeat do not pulse.

During a grab, `GrabInput` also reads the native thumbstick render component. `ComponentAxis` calibrates neutral/full-up rotations using synthetic axis states. It extracts the signed twist around that axis, excluding sideways tilt. The controller model’s tip supplies the laser direction. `PanelDrag` integrates only the captured controller’s vertical stick value into its relative translation with a dead zone, elapsed-time cap and depth bounds. This keeps rotation, size and the lateral grab offset intact. Grab input uses neither action manifests nor global input overrides.

The optional boolean `auto_leveling` defaults to true and is exposed in General settings. `HorizonAlignment` bypasses correction when it is disabled. Applying or reloading a change adopts the displayed pose as the raw placement and resets the easing clock, so disabling cannot expose an older raw roll and enabling starts smoothly. `HorizonAlignment` splits the panel's rotation relative to a reference frame into yaw about up, pitch about the level axis square to the long edge, and roll about the long edge (the desk tilt). It removes yaw and pitch within 5 degrees in total and keeps roll, so the long edge lands on the reference's right edge. The reference is the dashboard anchor while the dashboard is visible and the panel's center is within 0.6 m of it, otherwise a level frame facing the viewer's head taken at release, recenter or restore. Once the panel has been visible with the dashboard closed, it keeps the room frame until the next release or recenter, even with the dashboard open again, so toggling the dashboard in passthrough never turns it. When the panel follows a moved dashboard, `turn_with_dashboard` turns the room frame by the dashboard's change of heading and moves it to the panel. Without either reference, only pitch is removed. Steam places its dashboard partly by head roll, and the panel's 50° tilt magnifies a roll difference by about 1/cos 50°, so a merely room-level panel looked rotated next to it. Correcting about the panel normal, as before, levelled the edge but left a hand tilt as a visible twist. The correction eases as one rotation with quaternion slerp over 500 ms, and a change of reference eases from the correction shown; `place_panel` checks the reference each time it places, so a reference that changes in the same frame as a placement eases too. It preserves the panel normal and center. The VR loop keeps raw placement separate from displayed placement so corrections never accumulate in the grab transform. Grabs capture the displayed pose and bypass horizon correction entirely. Normal grip release starts a fresh 500 ms animation, including when the hand was stationary before release. Leaving the range eases the correction out. Cancellation freezes the visible pose, recenter resets assistance, and shutdown saves the displayed pose. Panels facing straight up/down skip alignment because horizon roll is undefined.

`KeyHaptics` retains the controller owning each accepted pointer press and sends release feedback to that owner. Each controller has its own feedback queue; clicks take priority over hover, and hover is suppressed until a click ends. Release uses a shorter pulse because equal API values felt stronger on release on Frame. `VrHaptics` uses an output-only action manifest and `TriggerHapticVibrationAction` restricted to the event controller’s hand source. Missing/unknown controllers receive no pulse; there is no fallback to the overlay-wide laser haptic API. The haptic action set binds no controller inputs and changes no global input settings.

When an app tab such as Brave is active, Steam's hidden main dashboard overlay retains a stale transform. `DashboardAnchor` uses the main tab only while visible; the visible dashboard bar then carries that mount with its full translation and rotation across all tabs. Overlay scale is removed without flattening pitch or roll. The bar reference remains continuous until recentering to avoid orientation jumps on tab switches. Both anchor and bar pose are saved so reopening directly into an app preserves the offset. Without a prior calibration, initial placement falls back beneath the live bar. Invisible overlays are never accepted as current poses.

## Japanese composition

`JapaneseComposer` owns a bounded in-memory preedit, romaji parsing and UTF-8 kana editing. Conversion goes through a `JapaneseConverter`: Mozc where the build has its server, with Anthy converting whenever Mozc can't ([Mozc server](#mozc-server)); otherwise Anthy, loaded dynamically on first conversion; or a test's own. Anthy's public C API provides segments with their readings and candidates, and `anthy_resize_segment` moves a boundary of its last conversion. When learning is allowed, Anthy runs as `framekeyboard`, in `$HOME`, or in the config folder when the keyboard was given one other than the user's own. Image exports, which only draw, run it with an anonymous personality, which reads and writes no record. `App` hands the composer a commit that reached the field, unless the field's hints rule out learning, and the converter learns it segment by segment: Anthy through `anthy_commit_segment`, Mozc in its own profile. Anthy's predictions come from a second context, since asking for them starts a new dictionary session the conversion still needs. Anthy's personality and home can only change across `anthy_quit`/`anthy_init`, and `anthy_quit` also forgets its overrides, so `restart_anthy()` releases every converter's contexts, quits, optionally deletes the record, and starts again with the dictionary, home and personality. It runs on the conversion worker for Clear, or when the learning Anthy runs with differs from the configured one, between conversions and under the lock that every Anthy call holds; live candidates wait meanwhile. The composer keeps live candidates for the reading they were converted from, and reuses their segments when conversion starts on the same reading; the converter's last conversion is tracked, since resizing continues from it. App asks the conversion worker for live candidates in its tick, once per reading, after every kana ([Japanese conversion](#japanese-conversion)); `Options::live_candidate_pause` makes them wait for a pause in typing instead, as they did, to compare the two. `CandidateStrip` lays the candidates out as one row of chips, scrolls it under a laser drag with the emoji grid's `Glide`, and reports a pick on release. ∨ gives it a list area too: the row keeps the chips that fit, the rest wrap into lines under it that scroll vertically instead. On the flick layout the list takes the keys' place, and the panel neither draws nor hits them; on full layouts it is a menu under the reading line, drawn over the keys, and no key takes a press while it is open. The flick layout's English mode shows its `latin_layout` page through `App::shown_layout()`, which geometry, hit testing and dictation mode use. ↶ reopens a commit only while `App` still holds it: any other press, the laser leaving with its trigger pulled or the other hand taking it, or input ending forgets it (a laser resting off the keys is watched while `holds_typing_state()` holds, as for swipe alternatives), and reopening queues Backspace key taps behind the committed text before restoring the reading. Candidate picks, script changes and Enter update local state before committing. Composition keys use `KeyboardState` for pointer ownership, visuals, modifier consumption and haptics, with native emission/repeat suppressed for those presses. Raw Ctrl/Alt/Meta shortcuts retain their normal key path, but unfinished composition is queued before native key-down. Once accepted, the controller owns that text, allowing the next preedit to begin while delivery waits. A synchronous rejection retains the preedit and blocks the forwarding action. Gamescope text commits use an asynchronous sync callback before a following key can be sent over the separate libei socket.

`EiSink` derives the Japanese text socket only from the documented `gamescope-N-ei` naming convention, preserving its directory and compositor number. Nonstandard key sockets require an explicit `--text-socket`; there is no fallback to gamescope-0 or the default Wayland display.

`GamescopeText` uses the pinned, generated version-1 input-method protocol. It feature-checks the manager/seat and handles unavailable connections. Discovery and commits progress through nonblocking flush/dispatch. Each handshake stage and commit has a one-second deadline. A commit timeout reports failure without killing the connection. Its ordering barrier remains until the late callback arrives, including after cancellation; native releases still pass. No timed-out text is automatically resubmitted. The protocol cannot establish whether the target received text before a timeout, so an explicit retry can duplicate text. A per-character commit counts the characters Gamescope acknowledged (`GamescopeText::acknowledged()`, reported as `KeySink::delivered_characters()`). Its retry keeps only the rest, starting with the character that timed out, so at most that one character can be typed twice. The count applies only to a commit the transport took: text refused before submission delivered nothing and is retried or handed back whole, and a count is never applied beyond its text. `EiSink` retries failed connections after 1, 2, 4 seconds up to 30 seconds, resets the delay on readiness, refuses text while native keys are held, and does not read target fields or clipboard data. Text and physical output share explicit launch gating. Transport commits are limited to 32 Unicode characters to stay below the compositor's temporary keymap capacity. The output controller splits longer retained Cangjie/Quick composition into paced chunks; the other local reading engines retain roughly 30 characters, or 72 raw keys
for Traditional Pinyin.

Gamescope types a single character on its ordinary keymap when one key level produces it with at most Shift, Control or Alt (`try_type_keysym` in Gamescope's `ime.cpp`). Any longer string goes through a fresh temporary keymap that Gamescope resets 100 ms later. Its keys are pressed back to back with identical timestamps. With SteamOS's IBus behind XIM, a busy X11 client such as Brave could apply those keymap changes late, turning letters into digits (`word235`), or reorder the keys. So `EiSink::on_keymap()` decides when a multi-character text is typed one character at a time:
- **With a target keymap:** every character must be on its current group under that same rule.
- **Without one:** Gamescope's libei device on the Frame sends no keymap, and its ordinary keymap is the layout Steam pushes (US by default), so every character must be printable ASCII.

`GamescopeText` then sends one character per commit, each after the previous acknowledgement and at least 20 ms after the previous send. The deletions of a replacement still travel as one batch before the first character. Other text, such as CJK or characters missing from the layout, stays one commit, because splitting it would only add keymap switches. A timeout or cancellation drops the unsent characters instead of typing them late. If focus changes after a whole commit is acknowledged but before the output queue collects its result, Send counts all its code points as delivered. The same rule applies once a desktop paste has settled. The app reads acknowledgements once per frame, so a word takes about one frame per character, and at least 20 ms.

### Japanese conversion

`JapaneseWorker` owns the converter, Mozc with Anthy behind it, and makes the calls to Mozc and Anthy on one thread, in the order asked: conversions, learning, Mozc's start, stop and Clear, and Anthy's restart. The one exception is saving what Mozc learned: the worker starts it, and it runs on a short-lived thread of its own (`save_mozc_learning()`), so a slow save holds up no conversion; stopping Mozc or clearing waits for it. Mozc replays the reading over IPC, tens of milliseconds for a long sentence, which on the VR thread dropped frames. The keyboard's composer converts nothing itself (`defer_conversion()`): a step that would call the converter throws `Deferred`, and App restores the copy it took before the step and posts the step with that copy. The worker runs the composer's own code on it with its converter, so the conversion rules are the same code, and hands the copy back; App adopts it whole when nothing changed meanwhile. A live request adopts only its candidates, unless the reading was cleared since, and the record of what the converter last converted, which the worker keeps and gives each copy, so resizing and learning continue from what Mozc really holds. A live request still waiting is replaced by a newer one, never past another request. Learning a phrase converts it again first if the converter converted another reading since. Answers come back in order: the VR thread takes them each tick, one atomic read when there are none, and the worker sleeps on a condition variable, with no timed wakeups.

変換 and a pick from the live candidates read what was last converted, so they wait until every answer is in, and a step that converts makes Japanese input wait for its answer. Meanwhile presses on keys, with their moves and releases, and candidate picks are held in order and replayed once it lands; a held pick applies only to the candidates it was tapped on. ⌫, Esc and ↶ pressed straight after 変換 leave it at once instead, as on a phone, giving up its answer; after any other key they wait their turn. A pick from a list made for an earlier reading goes through `split_live()`: it commits for the part of the reading it covers and leaves the rest composing, or does nothing where they don't fit. Typing alone never waits. Toolbar buttons pressed meanwhile wait their turn too, and input ending with the reading kept, as for Recenter or a move of the panel, keeps what waits, and a key still held then ends behind its press, let go or canceled as that end treats the keys pressed, since its own release may never come (a pointer switch, the headset coming off, a grab). Settings keeps the reading but drops what waits, as those presses were aimed at the keys it covers; anything that discards the reading drops it, and the requests the worker has not started for it. The VR thread calls only lock-free Mozc functions, the unsaved-learning count and a crash check (`waitid` with `WNOWAIT` on a published pid); starting, which creates the server's process, runs on the worker, which as the thread that created it also owns the server's parent-death signal. At shutdown App drops waiting requests, runs any learning still waiting, frees the converter on the worker, then stops Mozc there and joins. The word lists are read once under `std::call_once`; the worker's copies read a snapshot of the choice history, made again after each change, and the learning permission as it was when asked.

Japanese phrase pairs, preferred choices, completions and converter learning wait
for the output queue's delivery receipts. A phrase pair needs both receipts in
the same destination and shell field. Rejected, canceled or uncertain delivery
cannot train these stores. A certain explicit retry retains its receipt and learns
once if delivery succeeds. Pending conversion learning keeps a composer snapshot
only while needed; synchronous delivery uses the current composer. Clear learned
words and sensitive-purpose changes discard pending observations. The receipt
observer does nothing while there are none. An observed caret click invalidates
pending phrase adjacency without discarding confirmed individual selections.

### Mozc server

Mozc's server (`src/mozc.cpp`), installed as `lib/framekeyboard/framekeyboard-mozc` and found beside the executable in `engines/` in development builds, runs only while Japanese is the main or an additional language: `App::sync_mozc()` asks the worker to start it when Japanese is added and to stop it, saving what it learned, when Japanese is removed or the keyboard exits. The worker's thread itself starts only once Japanese needs it. Its profile is `mozc` in the config folder, apart from any Mozc the user runs, and it answers over its own abstract socket. Where bubblewrap is installed it runs at the path Mozc's watchdog expects, in a sandbox that sees the system read-only and can write only that profile; if bubblewrap itself fails, it runs without it. A conversion waits at most 0.3 s for an answer; Anthy converts until the server is up, while it restarts, and for a second after it misses its time. A server that crashes, or misses its time twice with no answer between, is started again; one that keeps stopping within a minute of its start is started again at once the first time, then after a delay that doubles from 0.5 s, and after five such stops it stays stopped, with Anthy converting, until Japanese is next added or the keyboard restarts. The VR thread only checks, without locks or waiting, whether a start is due (`mozc_needs_start()`). A build without the server converts with Anthy alone. See [Mozc](japanese.md#mozc).

### Nested desktops

SteamOS's Desktop runs Plasma as one window on Gamescope's second X display: a nested `kwin_wayland` that reads Gamescope's key codes with its own keymap. Gamescope's temporary keymap never reaches it, so text typed through it arrives as the number-row keys it was mapped to (`あいう` → `123`). The nested compositor offers no virtual-keyboard or input-method protocol to outside clients.

- **Detection:** `DesktopFocus` watches Gamescope's `GAMESCOPE_FOCUSED_WINDOW` and `GAMESCOPE_FOCUSABLE_WINDOWS` properties on its first X display. The focused window's process is a nested desktop when its program is `kwin_wayland`. Only those root properties, the focused window's title and the process's command line are read. X calls wait for the server, so a detached thread of its own makes them and shares only the answer: a server that accepts the connection and stops answering stalls that thread, never the VR loop or shutdown. It reconnects every 5 s after a failure.
- **Started inside the Desktop:** a keyboard launched there, such as from its terminal, inherits the Desktop's runtime directory (`/run/user/<uid>/nested_plasma`), private session bus and second X display, so `DesktopFocus` would watch the wrong display and never see a Gamescope app focused. In VR mode, before any thread or helper starts, a runtime directory nested in the login one makes the keyboard read the user manager's `Environment` with `busctl` over `/run/user/<uid>/bus`, within 2 s. It takes `XDG_RUNTIME_DIR`, `DBUS_SESSION_BUS_ADDRESS`, `DISPLAY`, `XAUTHORITY`, `WAYLAND_DISPLAY`, `XDG_SESSION_TYPE`, `XDG_CURRENT_DESKTOP`, `GAMESCOPE_WAYLAND_DISPLAY` and `LIBEI_SOCKET` from it, unsetting those it lacks, and then runs as one opened from the dashboard. If the manager doesn't answer, names another runtime directory or names no Gamescope display, the Desktop's values stay.
- **Unicode entry:** while a nested desktop has focus, `EiSink` sends any text with a character beyond printable ASCII as IBus Unicode entry instead of a Gamescope commit. Each character becomes Ctrl+Shift+U, its hex code and Space. Spaces and line breaks are plain Space and Enter, and deletions are Backspace taps.
  - The keys go out over libei one event per frame, at least 5 ms apart. With no gap, the Desktop's IBus reordered them; at 5 ms, mixed kana, kanji, Hangul and emoji arrived exactly in a disposable receiver.
  - About ten key events per character, so a character takes about ten frames.
  - The Desktop's own IBus does the entry, so it works in applications that use IBus there (Qt and GTK). The keys are physical positions, correct on US-like layouts.
  - Cancelling (hiding, a target change) sends nothing more: the keys the entry holds are released at once and the rest is dropped. A half-entered code may stay as IBus preedit in the Desktop application; cleaning it up with more keys could reach a different target. If the Desktop loses focus mid-entry, the entry stops the same way and fails, counting only whole characters as delivered. Native downs wait while an entry runs, as they do for Gamescope commits.
  - Printable ASCII still goes through Gamescope, which types it on its ordinary keymap.
- **Paste instead:** Typing → KDE Desktop Unicode set to Paste (`desktop_unicode_paste`) hands `EiSink` the clipboard writer. Such text is then written to the clipboard, and Ctrl+V follows once the clipboard holds it (Ctrl+Shift+V under a shell's `terminal` hint). The commit succeeds when an application asks for the text, and fails after 2 s; a paste counts as possibly arrived, never as delivered. Cancelling before Ctrl+V sends nothing; during it, Ctrl and V are released at once.
  - Password and PIN hints override Paste for direct typing. Private characters use Unicode key entry in the nested Desktop and never write to the clipboard, including queued keys and held repeats delivered after the hint ends. Moonlight has no non-clipboard Unicode route, so private non-ASCII characters are refused without retaining an Enter retry. Ordinary fields keep the configured Paste setting.
- **Streaming clients:** while Moonlight has the keys (`stream_client`, read by `DesktopFocus` from the focused program's name), Gamescope's temporary keymap reaches the streamed computer as number-row keys. `EiSink` then sends text beyond ASCII as a paste with Moonlight's Ctrl+Alt+Shift+V, written to Gamescope's X displays only (`Clipboard::write_gamescope`), which App hands it the first time a streaming client has the keys; Enter and Tab stay Gamescope's keys. The shortcut waits for 30 ms without a read, and a read counts as Moonlight's only from a reader that hadn't read before a shortcut (`Clipboard::readers_since`), since Gamescope reads every new clipboard. The paste is done once the client's reads have stopped for `stream_settle` (10 ms), as Moonlight reads twice; a reader that took a paste is never taken for Gamescope's, and readers are judged anew on each streaming focus. A paste nobody reads within 2 s, as in Moonlight's own windows, is typed through Gamescope instead; one only Gamescope read fails. `OutputController` gives it mixed text a character at a time (`Entry::one_by_one`), since a Linux PC types a longer paste as Ctrl+Shift+U entries that lose characters, and spaces key entries `stream_key_gap` apart, as the client takes a key pressed again at once for its repeat. `replaces_text()` is false there, so swipe alternatives go as Backspace taps (`taps_then_text`), and dictation types instead of pasting. Losing the client's focus mid-paste fails it before its keys.
- **Steam Remote Play without an active companion:** with Streaming support on, a keyboard request from Steam's streaming client (`steamlink_openvr-overlay`) opens a session of its own kind: the replacement bridge takes it only while the client's pass-through library is connected, and the helper sends text and key events to that library over a private socket instead of to Steam or Gamescope. `NativeReplacement` forwards every key of such a session with its Linux key code; the helper converts it to an SDL scancode through an explicit table and tracks the modifiers. While the keyboard's own pointer types into such a stream (`StreamLaser::sink`), the panel keeps mouse input, so SteamVR's laser lands on it as on Steam's keyboard and its events go unused, and the window-laser overlay shows for the whole session, so SteamVR's laser mode stays on wherever the laser points: with the laser on no overlay, a controller's trigger would also reach the PC as a gamepad's, and outside a game Steam's desktop controller layout there turns it into a mouse click that moves focus. `stream_support.cpp` owns the set-up for Steam's start, and the gate the folder Steam loads the library from. See [streamed games](streamed-games.md#through-steams-own-streaming-streaming-support).
- **Interface language:** `Localization` loads per-language JSON files (bundled from `locales/`, then the data and config folders' `locales/`), picks the language that `Options::system_language` names (main reads Steam's own setting from `~/.steam/registry.vdf`, then LC_ALL, LC_MESSAGES and LANG; tests leave it empty and get English) or the Debug card's choice for the run, and resolves keys through that language, its `fallback` and English, with CLDR plural rules and digit grouping from the files. App resolves text when it builds what the panel shows, checks the system language again when Settings opens (one stat while Steam's registry is unchanged) and reloads the files with Reload config. Interface text uses `PanelView::interface_font`; key legends, candidates, the reading and typed text keep the typing language's fonts. `record_label_fits` lets tests collect how each label fitted. See [localization design](localization-design.md).
- **Clipboard:** the Desktop keeps its own clipboard. The clipboard writer matches the focused KWin process reported by Gamescope to a single Wayland peer under `XDG_RUNTIME_DIR`. When KWin inherits the socket from its own `kwin_wayland_wrapper` parent, that parent also qualifies. Without a process ID it uses only SteamOS's `nested_plasma/wayland-0`. Ambiguous or missing matches cannot authorize a paste. The selected desktop receives the offer through data-control, using `ext_data_control_v1` where the compositor offers it, as KWin 6.6 does alone, else `zwlr_data_control_v1`. Offers it receives back are destroyed unread. An X display that refuses the writer, such as the Desktop's own Xwayland, which wants its auth file, isn't tried again until a new server makes its socket anew, as libxcb prints every refusal. Its applications paste only from that clipboard, so owning Gamescope's X displays doesn't count there: `Clipboard::desktop_result` reports the nested desktop's own, and while a nested desktop has the keys, neither the Unicode paste nor dictation's presses Ctrl+V without it. The Unicode paste then fails, and dictation types instead.
  - Paste confirmation follows the offer on its destination display. The clipboard worker checks both the X property write and the selection notification before crediting a reader. Gamescope's `GAMESCOPE_KEYBOARD_FOCUS_DISPLAY` identifies the receiving display. Without it, a single connected X display or one unambiguous X input focus can identify the destination.
  - Immediately before the paste key, the keyboard sets aside X events already waiting on the destination connection. The worker answers those requests in order, but they cannot confirm the new paste. If the queue is too large to establish that boundary promptly, the shortcut is withheld.
  - Immediately before V, the keyboard dispatches a bounded number of ready events on the destination's private Wayland connection. A queued cancellation or an unresolved backlog blocks the shortcut. Callbacks register requests in order so earlier reads cannot confirm the paste. Only the clipboard worker writes to reader pipes, so a stalled reader cannot delay this ownership check. Live dictation and editor Send wait for 100 ms after the latest completed read. Before confirming delivery, they check the destination connection again for queued requests, even if another display is holding up the worker. A new successful read restarts that interval. A failed request leaves delivery uncertain. While a live desktop paste settles, the output queue holds any subsequent text that would replace the same clipboard. The live phrase owns the shortcut receipt through completion or cancellation. Releasing it lets the queued text proceed in order.

Measured on the Frame under full CPU load, with a disposable Brave receiver flipping *there* and *three* (`tests/text_replace_probe.cpp` drives it): whole-string commits scrambled 12 of 120 words, and the per-character path 0 of 120. Acknowledgement alone, about 5 ms apart, still let IBus reorder keys.

While a Japanese, Chinese or Korean language is active, the renderer keeps a line for the reading under the toolbar, where a narrow keyboard's second toolbar row goes, with the candidates in the toolbar row, in every mode; the flick layout has a two-row band instead. Other languages keep that room, a narrow keyboard's second toolbar row in it, so the keys never change size or place between modes or languages. Kana/shift labels come from the selected language profile. Profile changes, target-focus loss and hiding discard unfinished composition. Laser FocusLeave releases only the identified controller's keys and retains composition because it does not change application focus; moving, resizing, pinning and recentering the panel release held keys and retain it for the same reason, and so does Settings, unless Apply changes the typing language or layout. Failed text submission keeps the preedit for recovery. The protocol reports submission availability, not application acceptance; application coverage needs separate tests.

## Swipe typing

`SwipeKeyboard` derives swipe letters from the active layout and the keymap's unshifted characters, so geometry and language stay independent. `SwipeLexicon` maps a word list onto those keys as a trie of collapsed key paths, folding letters without their own key to their base. `SwipeService` owns the encoder and the lexicon on one worker thread: module loading, list parsing, resampling, inference and the CTC prefix beam search never run on the VR loop. Switching swipe off frees the word list. Turning it off in Settings frees the encoder too, and the next prepare loads it again; the toolbar switch keeps it, so switching back skips the model load. The module stays mapped either way (`RTLD_NODELETE`). Results carry a request ID; cancellation bumps it so late results are ignored. App alone sends text. A later key press first waits for an outstanding swipe so the word cannot be overtaken. The trail repaints one pixel-aligned rectangle grown to whole keys: fractional clip edges leave translucent seams, and clips through a key can drop legend glyph fragments. The renderer keeps the trail in two layers that every pass copies: the path, which only gains segments once their smoothed points are settled, and the comet, redrawn while any piece of it is younger than its lifetime. A third layer takes the comet's stroke passes, in place of groups Cairo would allocate every frame. Each layer has pages of its own (`mapped_layer`), so it is zeroed only where drawn and given back whole. The layers stay from word to word while the panel is in use and give their pages back three seconds after a trail ends (`PanelRenderer::release_idle_layers`, from `App::tick`); they are freed under Settings and when the panel hides or shows (`settle()`), which also ends hover fades and the trail without a fade. The renderer stamps each point when it first paints it, so the view carries no times. The comet's decay and the path's fade after the swipe step at 30 fps.

Typing suggestions (`include/framekeyboard/word_suggestions.hpp`) read the same word lists into a `WordList`, a prefix index sorted by lower-cased key in one text buffer, apart from the swipe trie, whose key paths can't answer a prefix. `WordListLoader` parses it, with the user's words for it, on one thread that starts with the first request and is joined with App; only the latest request is loaded, and App adopts the result in its tick. App asks for it at the first letter typed and drops it after five minutes without typing, when suggestions go off, or for a language without a list; layouts of one language share it. A prefix search keeps only the best few matches, and the user's words are indexed by key, so a completion takes well under 0.1 ms. App follows the word being typed from the text its keys commit, swiped words included, never by reading the field: `track_typed()` keeps up to 256 bytes of what they typed since the cursor last may have moved, taken to start at a word's start, and the word is its last run of word characters. Backspace removes the last character, so it steps back into earlier words; past that text, the field's own, typing starts a word, as after anything that may move the cursor (`lose_word()`). While a word is being typed or completions show, `holds_typing_state()` keeps the text when the laser points away with its trigger at rest, as it keeps swipe alternatives. A canceled pointer forgets it only if it typed into the word last: when the other hand takes SteamVR's laser, its press reaches App before the first hand's pointer is canceled. `complete_word()` ranks the list's completions by frequency raised by `LearnedWords`, the per-list use counts in `words/<id>.tsv` in the config folder, written like the Japanese next words, a little after the last change and at exit. Picking a completion commits only its missing letters, so a wrong guess about the field deletes nothing.

The encoder is FUTO Swipe's `honorable_sturgeon` export, run by ExecuTorch with XNNPACK inside the optional `framekeyboard-swipe.so`, loaded with `dlopen` from beside the executable like the CJK adapters. ExecuTorch symbols stay private to that module, and its thread pool is limited to one thread. The beam search and scoring are this project's own (FUTO's GPL-3 library is not used); weights of 0.8 for log-frequency and 1.0 per letter were tuned on held-out FUTO swipes mapped onto these layouts. See [swipe typing](swipe-typing.md) for measurements and remaining work.

## Emoji picker

The picker is a second view of the same panel. `emoji_layout()` derives its keys from the active layout, so `KeyboardState`, the output queue and the key renderer handle Space, Backspace, Enter and the arrows unchanged, and the emoji key's Back acts like a toolbar button on release. `EmojiPicker` owns the grid and tabs in panel coordinates: one strip of categories laid out column by column, presses, drags, stick scrolling and the tone popup. It returns events, never haptics, and App alone sends text, through `OutputController::commit_text` so a whole sequence is one transport request. Opening first delivers a pending swiped word and commits composition (staying closed if that fails), then cancels every press and latched modifier.

`EmojiGlyphs` keeps emoji images off the VR thread. Its worker owns its own Pango font map, HarfBuzz buffer and Cairo surfaces: it checks once which sequences the color emoji font draws as one glyph, then draws images in the order App requests (nearest the view first), keeping at most 8 MB. A bitmap font's images are decoded from its PNG data rather than drawn as glyphs, so Cairo's glyph cache holds no second copy outside that limit. Closing the picker frees every image but Recent's and Favorites'. Only App's thread releases images, in `request()`, which runs from `tick()` and never during painting. The panel copies finished images and repaints only the grid, tab row and popup rectangles when they change. `bundled_emoji()` parses `emoji/emoji.tsv`, embedded at build time like the default profiles.

## Dictation routing

App snapshots the active profile and destination when capture starts. The [helper](dictation.md#helper-protocol) keeps that target with each queued phrase. When it requests a prompt, App combines the original profile hint with the permitted context at the cursor. The phrase also carries its spacing, casing and timeout rules through live previews and final delivery.

App checks the Whisper executable and the size of the selected file to decide whether offline recognition is ready. A single recognition worker owns the local speech process. It uses Nano for [eligible profiles](dictation.md#languages) when available and stops the old process before switching models. Nano and any Whisper retry share one local deadline. The worker also unloads an idle model while the microphone or server remains busy.

In server mode the helper shares a retry deadline across consecutive captures on the same endpoint. Audio buffered during local fallback stays local through the end of its phrase. The keyboard uses the current route ID and deadline for the mic icon, so an older request cannot redirect new speech.

## Code map

| Area | Files |
| --- | --- |
| Configuration and validation | `src/config.cpp`, `include/framekeyboard/config.hpp`; built-in resources `src/bundled.cpp` from `tools/embed_defaults.py` |
| Pointer/key ownership, XKB legends, uinput | `src/input.cpp` |
| Output queue, gate, delivered holds, retries and repeat | `src/output.cpp`, `include/framekeyboard/output.hpp` |
| Compositor key and text delivery | `src/ei_input.cpp`, `src/text_input.cpp` |
| Native rendering and hit regions | `src/panel.cpp`, with keycaps, cards, buttons and wells shared with the installer through `include/framekeyboard/paint.hpp` (`paint::key`, `paint::shift_legend`); Extended key collision areas `src/key_areas.cpp` |
| Settings, profile changes and composition dispatch | `src/app.cpp`, `src/settings_ui.cpp` |
| Theme picker and its pictures | `src/app_themes.cpp` (popup, scroll, one picture a frame, freed on hide), `src/theme_previews.cpp` (`ThemePreviewStore`: the cache folder's `index.txt`, stamped pictures and clean-up; `ThemePreviews`: the pictures in memory); `render_theme_preview` and the cards-only repaints (`theme_cards_damage`, `theme_hover_damage`) in `src/panel.cpp`; see [configuration](configuration.md) |
| Curved keyboard | `src/curve_bars.cpp` (the side handles and their decisions), bend and curvature in `src/placement.cpp` (`PanelBend`, `curvature_for_depth`), laser hits on the cylinder and `SetOverlayCurvature` in `src/vr.cpp` |
| Japanese reading and conversion | `src/japanese.cpp`; conversion worker `src/japanese_worker.cpp`; Mozc `src/mozc.cpp`; candidate row `src/candidates.cpp`; next phrases `src/next_words.cpp`; emoji candidates `src/emoji_words.cpp`; the simulator's candidates report `src/japanese_candidates.cpp` |
| Chinese and Korean composition | `src/cjk.cpp` (module loading, engine choice and the shared lock); adapters `src/cjk_hangul.cpp` (libhangul) and `src/cjk_models.cpp` (Chinese phonetic conversion); Cangjie and Quick `src/table_engine.cpp` |
| Dashboard focus and the out-of-sight cue | `include/framekeyboard/focus_visibility.hpp`; focus watchers `src/desktop_focus.cpp`; sampling in `src/vr.cpp` |
| Native keyboard replacement | `src/native_replacement.cpp`, `bridge/native_bridge.py`, `bridge/steam_bridge.js`; recovery guard `src/native_restore_guard.cpp` |
| Streaming support | `src/stream_support.cpp` (Steam's start and the gate's folder); library `stream/openvr_passthrough.c`, gate `stream/stream_gate.c`; the helper's stream socket and SDL key table in `bridge/native_bridge.py`; package check `tools/check_stream_library.py`; see [streamed games](streamed-games.md) |
| Swipe keys, word lists, decoding and worker | `src/swipe.cpp`, `include/framekeyboard/swipe.hpp`; encoder module `src/swipe_engine.cpp` |
| Emoji table, picker layout and grid, glyph worker | `src/emoji.cpp`, `src/emoji_glyphs.cpp`; table `emoji/emoji.tsv` from `tools/emoji_table.py` |
| Dictation editor and mode layout | `src/dictation_editor.cpp`, `src/dictation_mode.cpp`; App routing in `src/app.cpp`, drawing in `src/panel.cpp` |
| Dictation Send | `src/dictation_send.cpp` cuts the text into deliveries; App sends them one at a time through `OutputController` |
| Clipboard writer | `src/clipboard.cpp`: owns the X clipboard on every display and sets a nested Wayland desktop's clipboard through data-control (the standard ext protocol, or wlroots' older one), for paste Send and the Desktop's Unicode paste, on its own thread; reports the desktop's own clipboard apart, since its applications paste only from that; never reads either |
| Dictation helper and its client | `dictation/dictation_helper.py`, `src/dictation.cpp`, `include/framekeyboard/dictation.hpp`; protocol in [dictation](dictation.md#helper-protocol) |
| Offline recognizers | `src/dictation_engine.cpp` runs the shared pipe protocol. `src/cohere_engine.cpp` and `src/whisper_engine.cpp` each link their own static inference runtime. |
| Preview and command-line entry | `src/preview.cpp`, `src/main.cpp` |
| Desktop simulator | `src/simulator/`: `App` typing into a text field of its own in an SDL window, the `framekeyboard-simulator` target, linked with the keyboard's core and without OpenVR or Vulkan; see [simulator](simulator.md) |
| Installer | `src/installer/`: window, screens and wizard `installer.cpp`; real tasks `system_backend.cpp`, shared first-install setup and launch `setup.cpp`, `--simulate` `simulated_backend.cpp`; see [installer](installer.md) |
| Shortcut bar | `src/shortcuts.cpp`, `src/app_shortcuts.cpp`, `src/app_shortcut_editor.cpp`, `src/shortcut_editor.cpp`, `src/shortcut_runner.cpp`, `src/shortcut_launch.cpp`, `src/app_names.cpp`, `src/stream_app.cpp`; see the [design's code map](shortcut-bar-design.md#code-map) |
| Instance IPC | `src/instance.cpp` |
| Shell integration | `src/shell_protocol.cpp` (connection, session, lease), `src/shell_sink.cpp` (text sink between the output queue and the backend), `src/app_host.cpp` (App's side: contexts, hints, settings, themes, dictation), `src/shell_host.cpp` (matrices, update handover, preview renders); dispatch in `src/vr.cpp`. See [shell integration](integration.md) |
| Placement math and persistence | `src/placement.cpp`, `src/placement_store.cpp` |
| Grip model and haptic state | `src/grip.cpp`, `include/framekeyboard/feedback.hpp`, `include/framekeyboard/vr_haptics.hpp` |
| Haptic sounds | `src/key_sounds.cpp` plays synthesized pops through PipeWire. `KeySoundActivity` keeps the stream warm while a pointer is over the visible keyboard and closes it two seconds after the last departure. Hide, headset removal, mute and listening close it immediately |
| OpenVR lifecycle and event loop | `src/vr.cpp` |
| Tests and opt-in receiver probes | `tests/` |

## Chinese and Korean composition

`CjkComposer` loads a bundled engine adapter on demand with `dlopen`. The
main executable has no composition-library startup dependency. Each adapter links its
own engine library and exposes a versioned factory, `framekeyboard_create_cjk_v4`,
which takes the method and a learning folder and returns the private `CjkEngine`
interface (`src/cjk_engine.hpp`). A module may also export
`framekeyboard_prepare_cjk_v1` and its release, which load what the factory
will need before the engines' lock,
`framekeyboard_save_cjk_v1`, which flushes learned selections,
and `framekeyboard_clear_cjk_v1`, which forgets a learning folder in memory.
Every exception from the factory becomes the app's own before its module can
unload. The Chinese phonetic module finds both offline model packs in
`chinese/` beside its own binary.
Adapters and host are built together; engine objects are destroyed before their
module is unloaded. A missing engine rejects Apply, or falls back to English at
startup without overwriting the saved profile. Cangjie and Quick use
`TableEngine`, built into the keyboard, which reads SteamOS's IBus tables
through SQLite loaded on demand.

For interactive Pinyin and Zhuyin, the module exports
`framekeyboard_create_lazy_cjk_v1`. It builds a lightweight composer
with an app-owned `ChineseModelCache`. The module remains loaded until
its last composer and the cache's worker are gone. Only a selected, visible
phonetic method requests its model. Saving additional languages only
retains table composers for Cangjie and Quick. Synchronous reports and
release validation use the original factory.

One background thread per keyboard serializes model loads and idle
destruction. It keeps the latest waiting request and does file verification,
table construction and weight packing outside the handoff and engine locks.
An open reading pins its model. Finishing the reading, hiding the panel or
leaving the method starts a five-minute grace period. Applying or reloading
a configuration retires removed methods immediately. The loader drops queued
requests and discards a late load if its method is still absent. The worker sleeps
until a request or expiry, so eviction works even when a hidden panel
receives no ticks. An active Traditional method can keep the shared pack
alive after the other method's graphs have gone.

The UI keeps the spelling while cold. The first Zhuyin key can echo
before a table is available. Further keys requiring syllable validation,
and commands that need a candidate, use the same ordered input queue as
ranking. An obsolete load cannot deliver to a new field. A failed load
discards queued actions and reports an error. Hosted hide preserves a
settled menu and its highlight separately from the neural session. On
resume it reattaches the model before exposing the menu again.

The engine keeps bounded Pinyin or Zhuyin state, or two-set Hangul's open
syllable. A character language model scores candidates from the Simplified
Pinyin reading table or the Traditional Zhuyin reading table. Traditional
Pinyin uses the latter across compatible tones. Interactive ranking runs on a
worker that sleeps between requests. A newer reading cancels obsolete work.
The initial search stops final scoring once five choices are settled. Opening
the list requests up to 50 for the active reading with the same context and
session. The worker caches the two answers separately. The composer appends
new choices without moving the original five, and closing the list cancels
unfinished expansion. Only the compact row affects automatic overflow.
When one controller takes over from the other, the departing laser releases
only its own candidate capture. A click outside the keyboard, a loss of the
active pointer without a handoff or a change of field clears typing context.
The optional `framekeyboard_page_pinyin_v1` hook uses the same ordered
expansion for keyboard paging. The engine keeps an absolute selection and
exposes a five-choice slice with page-relative indices. A page request
defers subsequent selection keys until their page is ready. If the same
field changes learning policy, the engine retains the absolute selection,
rebuilds the initial list and requests the page again under the new policy.
This also covers application identification on replay after the page is
ready. The app discards waiting input if the requested position no longer
exists. A press on the previous row that outlasts the page request is retired
before queued commands run, even if the strip has yet to repaint. Opening
the pointer menu exposes the full list again. Edits retire
both views together.
An acknowledged selection from a later page can return to the first page.
An exact learned Pinyin phrase of 2–12 Han characters can also return
when it fell outside the beam. The engine checks its full spelling against
the current dictionary, including explicit syllable boundaries.

The Chinese script switch shares the toolbar action used by Japanese.
It commits before changing the temporary input mode and keeps the Chinese
profile loaded. Latin mode bypasses phonetic input, punctuation conversion,
Pinyin swipe recognition and phonetic key legends. Password and PIN fields
continue to bypass the composer.

Quick English shares the English (US) swipe word list, case rules and
learning file. The language selection stays in place. The swipe keyboard
takes its geometry from the visible layout, including the Japanese flick
keyboard's English page. An open Japanese reading keeps its candidates.
Switching scripts clears alternatives, partial words and pending spacing.
A switch during Chinese or English swipe decoding waits for delivery in
the original mode. The swipe worker prepares the next word list while
ordinary taps continue to work.

`src/chinese_phrases.inc` contains 276 manually specified everyday and game
chat readings. Each has two integer frequency weights. Each weight is
the bit length of the number of non-overlapping occurrences within every
17th indexed training window, starting at zero. The Simplified sample used
3,162,999 scale and continuation windows. The Traditional sample used
3,061,478 base windows, counting each source file once. Only aggregate
counts for the predefined phrases were used. No private learning records
or evaluation inputs go into these counts.

`src/chinese_phrases.hpp` matches a whole syllable or its initial at each
boundary. A separate check allows exactly one neighbouring QWERTY letter
in an incomplete full spelling. Both paths validate the result against the
loaded reading table and use no additional neural forwards. The row keeps
track of which choices consume all raw keys, including any unparsed tail.
The original spelling survives undo, and these picks bypass learning.
Opening the list keeps the first five in place and can recover displaced
native choices. Full Pinyin and Zhuyin can expose a matching game term
before personalization. A cue in the existing field context can promote it
to first place. Shopping cues suppress that promotion.

Pinyin segment correction retains the raw keys, the selected conversion
and the key offset after each Han character. Moving the selection queries
only its spelling, using the unchanged left side as additional context.
The active range uses byte offsets in the displayed text. Replacing it
realigns the conversion, so a single syllable can split into two and vice
versa. The raw suffix stays editable. A correction retains its covered
key count when a change in learning policy retires the menu during a
hosted pause. On resume, only the unconverted suffix follows the edited
text. Confirming the result goes through
the same delivery receipt as a whole-word choice. No cross-commit text
buffer or new learning file is used.

Traditional Pinyin can apply an explicit tone to a disputed syllable in the
expanded list. The model module uses the displayed alignment and the reading
table to find compatible tones. The composer keeps the original order for
reset and clears the preference on edits. This does not run a second model.

An optional composer hook scopes Traditional Pinyin and Zhuyin learning to
the stable application identity. Application-specific records use a digest
of the identity and share a bounded per-method file. Unknown applications
retain the existing unscoped store. A pending learning receipt keeps the
store and scope it belonged to at admission. A scope change cancels pointer
presses on candidate chips. Local editors, previews and fields that disallow learning suppress
these suggestions. Manual vocabulary and compatible multi-character picks
can supply one additional suggestion at rank two before tone correction.
The reading of the complete replacement is checked again before display.

Simplified Pinyin uses native Q8 CPU inference. At each spelling position it keeps
up to 64 partial conversions and drops those more than eight natural-log score
units behind the best. A per-composition cache reuses the model's attention
state and next-character scores for surviving prefixes, within a 32 MiB budget.
Both Pinyin modes share immutable score and attention buffers within a composition.
One checkpoint can use up to half that budget for the pending paths seven letters
behind the end of the spelling, including paths that cross the checkpoint.
Reuse requires the same model context and identical earlier arcs, including
reachability, separators, suffixes and dense-input limits. The final ranking
is recomputed for the current spelling.
Native Q8 search scores the beam in eight-row tiles, padding the last tile to
keep ARM rounding consistent as cache hits change which rows need evaluation.
All tiles reuse the same eight attention slots. Reference inference retains 32. Field cancellation
invalidates these entries. Terminal and private-field handling disables reuse.
Traditional Pinyin and Zhuyin share the adapted Taiwan pack, including its
weights, vocabulary and reading table. Each method has its own search state,
graph buffers and composition caches. Traditional Pinyin uses the same
bounded Q8 search settings as Simplified Pinyin. Zhuyin keeps up to 128
partial conversions with a cutoff of 12 natural-log units behind the best.

The Taiwan model learned to predict the next character. After 423,214 base
updates it trained for another 40,710 updates on Taiwan text, conversational
text, human dialogue and native requests. Only the final weights are needed
for inference. The spelling rules and tone constraints stay in the decoder.
Both 15M packs use eight layers, width 320 and five 64-channel heads.
The feed-forward width is 1,248 for Simplified and 1,024 for Traditional.
The loader checks the configured dimensions against the weight tensors.
The cache accounts for per-token key and value sizes.
For multi-token input, GGML's scaled softmax adds one mask shared by all
layers, heads and beams. Each query can attend to the cached prefix, earlier
tokens and itself. The mask adds negative infinity to future positions.
Single-token decoding needs no mask.
On ARM CPUs with I8MM and an available GGML CPU repacking backend,
all three native modes repack the feed-forward and attention projections for
single-token, eight-row inference. Both Traditional modes also repack the
vocabulary projection. Simplified keeps its original 6,513-row projection
because padding changes rounding. Prefill and one-row inference use the original
tensors. Each group falls back independently if packing is unsupported or fails.
Zhuyin reuses a single pre-rerank beam instead of the Pinyin row memo.
Its root, metadata and unique KV ancestors must fit 32 MiB. If the newest
checkpoint does not fit, it retains the last fitting one and extends from that
older prefix when it still matches. Reuse requires an exact completed-syllable prefix
and exact truncated context under the same live session owner and epoch.
During a longer rebuild it also saves completed intermediate prefixes before
cutoff and final reranking. A newer syllable can then reuse that exact work even
when it interrupted the older calculation; obsolete menus still cannot publish.
Final phrase/channel and boundary scores are always recomputed. Field changes,
cancellation and private/terminal policy retire the transient state off the UI
thread, as for Pinyin caches. `FRAMEKEYBOARD_ZHUYIN_SEARCH=reference` selects
the full-width, unpruned floating-point Zhuyin reference. Both use the complete
tone-compatible arcs and the same final scoring.
`FRAMEKEYBOARD_TRADITIONAL_PINYIN_SEARCH=reference` selects TP's
floating-point 128-beam reference search without changing its editable window;
Simplified Pinyin keeps its independent search setting.
For native Pinyin, a reading whose shortest complete segmentation
cannot fit beside the retained context reserves 48 output positions and keeps
at most the last 15 context characters. Only this dense case excludes longer
segmentation paths that cannot finish within the reservation. Simplified
readings of 30 keys or fewer always retain their previous context and
sliding-window behavior. Reading-table bounds are cached while
the preedit updates, so checking whether the next key needs a flush does no
parsing or inference.
Only the active reading can publish its candidate list. Number-key selections
and subsequent presses wait in order when conversion is still pending.
A shortcut or macro remembers its original target when the bar button goes
down. Before committing Chinese text it finishes the other hand's held tap,
checks the destination again and waits for any new ranking. A While held
macro released during that wait runs once if it is still valid.

A press on a Chinese candidate is provisional until release. A press that
started in a gap or stopped a glide can scroll but cannot claim input.
A forwarded key, shortcut or macro waits for a confirmed choice. The
press identifier distinguishes a new tap at the same coordinates. Dragging
off, canceling, replacing the row or changing targets drops dependent commands.
After a successful pick the input queue checks for further ranking work before
continuing. A plain competing number or page tap belongs to the old row,
so it cannot become a stray character after the pick. The queue preserves
the gesture until Shift and any downward pull have been resolved. Zhuyin
digits outside 1–5 keep their phonetic meaning. Emoji and caret taps that
would overtake the pick are discarded.

If a lookup starts after a press on Emoji, a dictation key or the editor,
release retires the pointer and cancels that older action. The queued choice
still goes to its original destination. A panel move or pointer switch can
supply a release for a queued typing key. For a held dictation control the
same transition queues a cancellation, even after a pointer move. A complete
press and release already in the queue still runs in order.
A Pull for Shift gesture can change an immediate reading edit into a symbol
that needs the conversion. The app releases the key and keeps the resolved
pull ahead of later presses, with its original modifiers and privacy policy.
Both release and replay check the field again before deciding whether a
tap or pull must wait. Resolving an application identity can start another
lookup even when the previous one has finished.
For a numbered Pinyin or Zhuyin selection, the press retains the displayed
text. If the press itself identifies the app, the composer returns the
previously numbered choices, the highlight and the chooser state before
rebuilding the row. A fresh number press binds its slot. Pinyin Space and
Zhuyin chooser Enter bind the highlight. The latter selects within the
reading and leaves delivery for the next Enter. Navigation revalidates the
highlight before cycling or entering Pinyin correction. In Zhuyin the first
Escape exits the chooser. Horizontal movement, Home and End edit the reading
cursor directly. Input queued during a lookup or page change still uses the
requested row. A tap selects that text at its current index under the active
field policy. If the new row omits it, the reading stays open. A pull still
produces the shifted symbol.
A tap on a swipe-enabled letter uses the same wait and replay rules for
a shifted character or a full Pinyin reading. The keyboard releases the
pointer immediately and keeps only the tap data, including its original
privacy policy. Discarding the composition drops any deferred tap or pull.
The optional `framekeyboard_set_cjk_rank_policy_v1` hook distinguishes a hidden
panel from a visible field with caching disabled. Hiding cancels ranking and
retires transient caches. A hosted reading retains its settled first page.
An interrupted lookup restarts after the current field policy is checked on show.
For a pending initial Pinyin or Zhuyin row, the renderer schedules a single
wake after 200 ms. Further edits during the same wait retain the deadline.
If the row is still empty, a noninteractive ring and a label in the typing
script occupy the start of the candidate row. The ring alone repaints at
30 fps. A result, cancellation or hide ends the wait. Expanding an existing
row keeps the original candidates visible.
The Korean module
supplies Korean syllable assembly and finishes a syllable once the next one
starts, which the app sends at once, as a PC's Korean IME does: `finished()`
reports it, and it stays part of the engine's text until `drop_finished()`
after delivery; `cancel_open()` drops only the open syllable, keeping finished
text for its commit. Pinyin and Zhuyin take Esc's steps the same way: the
reading, then, with nothing else left, front text the field refused.
Zhuyin records byte offsets for the units in the displayed conversion.
On selection it fixes the surrounding units to their displayed text before
replacing the active span. This preserves neighboring characters, literal
syllables and multi-character punctuation without learning them as choices.
Reaccepting a prior pick unchanged keeps its original learning intent.
Eligibility follows each Zhuyin selection group. A privacy or application
change retires existing learning intents, including those in a refused
prefix, without changing the displayed text or group boundaries. New
eligible picks in the same reading can still receive their own receipts.

Zhuyin keeps 30 completed units editable.
Appending a 31st sends ten leading converted units, leaving twenty plus the
incoming unit. For an insertion inside the reading, only units to the left
of the cursor can be sent. Punctuation that seals a syllable reserves both
slots before changing the grid. If no safe prefix fits, the key is refused
and the original reading and cursor remain available.
On append, non-default selected groups crossing the ten-unit boundary are sent whole;
fixed punctuation consumes one unit even when it contains multiple characters.
This changes when text becomes final and can change later candidate rankings.
Finished text remains owned by the composer until admission, with bounded
headroom for the remaining raw reading. A separate optional learning snapshot
attaches only its selected groups to that prefix's delivery receipt. Refused
prefixes retain their learning intent; tail cancellation does not learn them,
and acknowledged prefixes cannot learn twice.
A mid-reading insertion frees only the slots it needs. Splitting a selected
group preserves its fixed text and retires that group's learning intent.
After the 30-unit menu settles, the first body key of the next syllable may
precompute the prospective twenty-unit suffix on the idle ranking worker.
This work cannot publish a menu or learn a selection. It stops after at most
24 model forwards, and foreground ranking cancels it. The main retained cache
is retired first, so the combined retained budget remains 32 MiB. A stable
field predicts context including the displayed ten-unit prefix, but reuse
requires its actual delivery receipt and exact effective context. An anonymous
receiver predicts empty context and can reuse it only after delivery and an
actual lookup with that context. Reading, prefix, cursor, session and generation
checks still apply. Edits, cancellation, privacy changes and late or failed
receipts discard the guess. Stopping at exactly thirty units starts no idle work.

Both Pinyin methods retain up to 72 raw keys, including explicit syllable
separators and selected prefixes. Reaching the bound does not deliver text;
only a further key requests a prefix flush. That flush consumes complete
syllables from the displayed conversion, prefers an agreed displayed prefix,
and normally reduces the editable raw tail to at most 24 keys for Simplified
or 48 for Traditional. A shorter
convertible or selected prefix still makes safe progress; only a reading with
no safe prefix or a full retry buffer refuses the new key. A refusal leaves
the reading untouched. Undelivered fronts are bounded so their text and a full
editable tail fit the output queue.
For Simplified Pinyin the flush uses the smallest sufficient
shared/aligned boundary among the displayed candidates, or the longest shared
boundary below that target. With no shared boundary it sends explicit selections
alone, or one displayed default syllable when there are none. This changes when
long-input text becomes final and can change later
candidate rankings. A standalone erhua `r` stays with its preceding converted
character. Explicit selections in a flushed Simplified prefix retain their
learning intent through refused delivery and tail cancellation; only a confirmed
prefix delivery learns them. The retry front reserves space for the full raw
tail inside the same 1024-code-point output limit.
Both native Pinyin methods also request a prefix flush before a further key can
exceed 48 composing syllables. It normally reduces this dense tail to 32 raw
keys, using the same displayed-prefix and refusal rules. Backspace and selected
prefix undo update this bound. An invalid suffix remains editable and cannot
cause an over-depth completion to enter the decoder.
The model's position table remains unchanged: every forward pass uses at most
63 context/output characters plus BOS, with absolute positions restarted when
the history slides. The Pinyin model API explicitly rejects raw readings over 72
keys. Its beam and finite raw endpoints bound transient hypothesis KV storage.

The app releases physical holds and gates commits using the same transport rules
as Japanese. Failed commits retain preedit. Space or a candidate selection commits
a completed Pinyin reading; an open Hangul syllable commits before forwarding keys, Esc excepted, which drops it.
Profile Apply prepares engines before changing the active model. Missing build
support or dictionaries leaves the prior profile usable.

Chinese composition learns confirmed selections when learning is allowed and
the app has supplied a private learning folder. The composer owns choices
and pending text until output admission. Queued input and release-to-type
taps carry a terminal restriction across replay, including when the same
field switches to ordinary text. Erasing the last restricted choice lets
subsequent ordinary selections learn. A synchronous refusal keeps the preedit;
after admission the composer clears and `OutputController` owns pending delivery.
For asynchronous delivery, optional `framekeyboard_snapshot_cjk_learning_v1`
module exports retain the exact selected conversion without holding an engine
lock while the receiver decides. A receipt confirms learning only after every
part arrives in the same destination and field. Refusal, cancellation, a focus
or private/terminal-field transition, and Clear learned words discard pending
learning. An unambiguous explicit retry in the same field can confirm it once.
Chinese learning and receiver-free candidate inspection are described in
[language setup](languages.md#chinese-engines) and the
[simulator guide](simulator.md#chinese-candidates).

Shell previews build their own engine on a worker thread. One process-wide lock
serializes engine creation, calls and destruction across the module map and
shared engine state; tables and prepared language data load before it,
and a module stays loaded until its composer holds it. Korean Backspace takes a jamo of the open syllable
through libhangul; sent syllables are the target's to delete. Hangul has its own
adapter and retains no Chinese state or initialization storage. No engine changes
the system IBus selection.

## Independent Unicode character output

The optional table-context experiment keeps its last two acknowledged characters
in App, separate from local composition. A bounded receipt ledger uses the
output queue's pending-entry count and completion/failure/cancel generations.
Successful composer resets preserve acknowledged adjacency; field/input-session
invalidation clears it. Quick's front delivery uses the same path. Both receipts
and invalidation affect future lookups; an already-presented candidate list stays
fixed until normal reading mutation, so pointer, Space and digit acceptance keep
the same displayed identity. Existing field/profile resets still discard composition.
The existing off-key caret watch includes this table adjacency state. There is
no additional timer or text-field query, and sensitive/unknown targets do not
retain context. Counts are shared immutable public data; personal context is not
persisted.

`LanguageMap::symbol` resolves the selected XKB profile without legend overrides.
Its compose state handles dead accents locally. `App` sends printable characters
through the Gamescope text connection and retains a failed commit for retry.
Local Caps/Num toggles share pointer ownership without changing compositor locks.
Text repeat is bounded and canceled with its pointer; native controls keep the
existing backend repeat path. Numpad navigation is sent as explicit Home/arrows/etc.

`EiSink` reads the advertised keymap once per keyboard device and tracks group
updates. Ctrl/Alt letter shortcuts and dedicated Copy/Paste search that map for
the intended Latin symbol, with a conventional physical fallback where metadata
is absent. This lookup neither changes the system keymap nor reads app text.

After a libei disconnect, `EiSink` clears held keys and reports one input reset.
Reconnect uses nonblocking Unix sockets and frame-by-frame negotiation with a
three-second deadline, retrying after 1, 2, 4 seconds up to 30 seconds. A ready
keyboard resets the backoff. Reconnection also recreates the Unicode transport;
old holds and text are never replayed. The initial launch alone may wait up to
three seconds for the first keyboard.

AUX head-cursor clicks use the existing OpenVR overlay mouse events. Laser movement accepts tracked HMD and controller poses. Grip reads and haptic output remain controller-specific. Device/cursor ownership prevents a controller reusing cursor zero from releasing an HMD capture. Tracking loss and dashboard hiding cancel either source. Handle-click logs contain source metadata only, with no key coordinates or typed text.

While a controller owns a laser-line capture, `GrabInput` reads only that controller's thumbstick without querying or requiring grip. It supplies the calibrated tip ray at capture so depth follows the same laser direction as grip movement. The laser path polls no render components while idle; an AUX/HMD capture has no stick source and cannot borrow a controller's axis. Missing stick/model data returns zero depth while tracked pose movement remains available.

## Optional native keyboard replacement

`NativeReplacement` wraps the local sink and owns a temporary Python helper over a private socketpair. The VR thread exchanges bounded, nonblocking packets. The helper talks to Steam's localhost CDP endpoint, and listens on a private socket in the user's runtime folder (`framekeyboard-stream.sock`) for Streaming support's library in Steam's streaming client; SharedJSContext owns presentation hooks and a 900 ms lease. Only completed VR-loop iterations can renew that lease. Each status/target generation also requires a visible-panel acknowledgement within 400 ms. A separate VR watchdog hides every overlay the keyboard made (`OverlayRegistry`) if the main loop stalls, and also watches while the window laser holds SteamVR's laser mode; after a stall only that laser armed, the keyboard shows again unchanged. The helper recovers a main loop that stops progressing even if the watchdog stays alive. Explicit profile/engine preparation and settings barriers have bounded slow-work deadlines. Main-thread runtime-call scopes and system-resume detection provide separate bounded grace periods, including when SteamVR blocks both threads. Independent watchdog traffic cannot renew takeover readiness or extend those deadlines. See [recovery timing](native-replacement.md#presentation-and-fallback).

The CDP client connects to Steam's existing `127.0.0.1:8080` endpoint, bypasses HTTP proxies and rejects redirects. It opens no debugging listener. SteamOS's optional port 8081 forwarder serves remote debugging clients and is unused by this connection. The bridge checks Linux's TCP listener tables before connecting and periodically while active. It rejects replacement if a listener on 8080 is bound outside loopback, or if the checks cannot run. Port 8081 is not an availability gate. These checks do not configure ports or services. Missing or rejected debugger access leaves replacement inactive and native input available.

Supported Steam sessions deliver Unicode and plain Enter/Backspace/Tab/arrows through a retained field callback or the virtual-keyboard manager's owning document. The bridge closes native presentation completely and preserves only the corresponding manager's logical open state and typing target. It accepts requests only when that owner's provider can restore the same Steam target independently. Minimal Frame-local Gamescope requests use the local backend after an independent native guard resolves the exact overlay and arms recovery. With Streaming support, requests from Steam's streaming client (`steamlink_openvr-overlay`, any minimal flags) are taken the same way while its pass-through library is connected, and their input goes to that library ([streams from a PC](#nested-desktops)). Other external modes, buffered, mismatched and unknown requests stay native. Steam sessions block unsupported physical controls and shortcuts so they cannot reach another local app; local-app sessions retain libei routing. Asynchronous text commits are retained until acknowledged; a failed commit stays available for explicit retry, while cancellation invalidates late acknowledgements. Runtime details, compatibility and acceptance checks are in [native replacement](native-replacement.md).

Steam field takeover requires a direct callback or a connected editable input,
textarea or rich-text (contenteditable) field in the manager's own document,
validated by Steam's current or last field ref.
When Steam's validity predicate checks the wrong document, a ref selected
synchronously during the owner's DOM focus or click event establishes the association.
Polling or an unrelated ref change cannot establish it.
DOM edits and caret operations stay in that document without reading its text
or relying on compositor focus. Target loss ends the session; target changes
invalidate queued input. A dashboard button request without a field may show
the panel, but plain text has no recipient. The global controller-text route
is never used. Literal text and named controls are distinct IPC operations.

The bridge hooks each Steam window's keyboard manager when it installs, and
every inspection reads Steam's window list again: it adopts windows Steam opens
later, such as a game's overlay when the game starts, with the same feature
checks, and drops a closed window's hooks after ending any session it holds. A
later window that cannot be hooked stays native without ending replacement for
the others. While the bridge holds a DOM field, its hooks on Steam's gamepad
navigation (`FocusItemUnderMouse`, `TakeFocusIfNothingIsFocused` and the
navigation tree's `TakeFocus`) skip the steps that would move focus off that
field when Steam replays overlay focus or a controller button arrives. See
[coverage](native-replacement.md#coverage).

`ReplacementPresentation` separates resident panel visibility from process lifetime. In VR replacement mode, X releases input and emits a request-scoped dismissal that clears the retained target without reopening native presentation. Only semantic target/open changes create new generations; duplicate provider callbacks cannot create a reopen loop. A supported native keyboard button toggles an acknowledged panel off across owners, including after returning from a closed app. Explicit Steam field shows are tracked through the manager and transfer the target instead. The helper and lease remain active while hidden. A later eligible request follows the normal visible-panel readiness handshake. Explicit Settings Quit, signals and runtime shutdown still exit and withdraw replacement. Ordinary mode and desktop preview retain X-to-exit.

Losing a Steam field ends its replacement session and hides the panel. It never
authorizes a switch to compositor input, because field loss does not establish
local focus. The new request generation cancels old output and holds before a
later summon or field focus can acquire another session.

Dashboard frame selection is separate from DOM field focus. A hidden Steam
document cannot remain an input owner. A selected-frame change invalidates the
old request before another dispatch. While the panel is open, it follows a
supported Steam frame or a local frame whose exact overlay was acquired through
a native request earlier in this bridge lifetime. The map is bounded to 16
frames. Local handoff needs a fresh independent guard acknowledgement and an
OpenVR active-dashboard-overlay check; its recovery also rejects abandoned
targets. Unknown frames close the old session. X, fallback and expiry do not
create new handoffs.

## Release updates

`Updates` owns a private Python child and polls bounded nonblocking status packets. Settings retains the offer in process memory and resets the latest-version message after five seconds. `check_periodically` runs silent checks on the boot clock, which counts sleep: they leave `state_` alone until an offer arrives, skip the helper's failure records, and close the channel afterwards so the child exits by itself and `tick` reaps it, without the VR thread waiting. `update/update_helper.py` verifies fixed-repository HTTPS assets, SHA-256, safe archive paths, AArch64 binaries and copied profiles before requesting restart. `main` destroys App, VR/input/replacement and the instance owner before sending activation. The helper switches versioned links under the installation lock, launches the new build with preserved arguments and waits for three seconds of completed-loop progress through a private startup socket. Startup failure restores and relaunches the prior release. A service-managed original process remains alive after cleanup until the helper verifies the successor has become systemd's MainPID; rollback transfers ownership the same way. Manual launches use the existing parent-exit protocol. Downloads and validation never run on the VR thread. See [updates](updates.md).
