// Evaluated only in Steam's SharedJSContext. Never read field or clipboard text.
// Native presentation is closed; input stays bound to the owning Steam window.
((statusListener) => function installNativeBridge(
    root, testStore, externalSupported, adoptOpenMs, forceNotification) {
    "use strict";
    const VERSION = 1, LEASE_MS = 900, REQUEST_MS = 400, IDLE_INSPECT_MS = 100, STATUS_CHECK_MS = 50;
    // The status a bridge leaves for its successor, in Steam's shared context:
    // open, flags, dispatch and key, never text. It is kept current until a
    // successor takes it or HANDOFF_MS pass, longer than an update's restart.
    const HANDOFF = "__fullKeyboardNativeStatusV1", HANDOFF_MS = 60000;
    const now = () => root.performance.now();
    // The store that holds Steam's shared VR keyboard state is module-private.
    // Both Steam interface builds are supported, picked here on every install.
    // The older one (webpack) exposes a registry that reaches the store; the
    // one a newer Steam client brings (Vite bundles, seen on Frames after the
    // SteamOS 0.5.10 update) does not. There, the same state is mirrored from
    // Steam's own status notification, which is what updates that store.
    // Until the first notification, or a status the outgoing version handed
    // over in an update, the state is unknown: nothing is hidden or held, so a
    // keyboard Steam opened before this install stays visible and usable.
    // forceNotification, a developer switch, takes the notification path even
    // where the store exists, to try it on the older interface.
    let store = testStore;
    if (!store && forceNotification !== true && root.webpackChunksteamui) {
        let require;
        const chunks = root.webpackChunksteamui;
        if (typeof chunks.push !== "function") throw Error("steam-ui-unavailable");
        const id = Symbol("framekeyboard");
        chunks.push([[id], {}, r => { require = r; }]);
        const index = chunks.findIndex(c => c[0]?.[0] === id);
        if (index >= 0) chunks.splice(index, 1);
        for (const key of Object.keys(require?.m || {})) {
            if (!String(require.m[key]).includes("get VRKeyboardStatus()")) continue;
            for (const value of Object.values(require(key))) {
                if (value && typeof value === "object" && "VRKeyboardStatus" in value &&
                    value.m_VRKeyboardState) { store = value; break; }
            }
            if (store) break;
        }
    }
    const popup = root.g_PopupManager?.GetPopupForVROverlayKey?.("valve.steam.gamepadui.keyboard");
    const win = popup?.m_popup || popup?.window;
    const windowApi = win?.SteamClient?.Window;
    const keyboardApi = root.SteamClient?.OpenVR?.Keyboard;
    const steamManagers = () => {
        const windows = root.SteamUIStore?.WindowStore?.SteamUIWindows;
        return Array.isArray(windows) ? windows.map(w => w?.VirtualKeyboardManager).filter(Boolean) : [];
    };
    const managers = steamManagers();
    if (!win?.document || !windowApi || !managers.length ||
        typeof windowApi.ShowWindow !== "function" || typeof windowApi.BringToFront !== "function" ||
        !store?.m_VRKeyboardState && typeof keyboardApi?.RegisterForStatus !== "function")
        throw Error("steam-hooks-unavailable");
    // Where the store is found, it stays the source for this install; a store
    // whose state later goes missing is a changed store, not a reason to switch.
    const fromStore = !!store?.m_VRKeyboardState;
    // Steam's notification order is open, flags, initial text, app id, dispatch
    // and overlay key. The initial text is never read, not even its type. The
    // mirror holds what the store would: only the open flag must be a boolean,
    // and the other three are kept as they arrive, never coerced or defaulted.
    // The strict checks in localTarget, streamTarget and potential leave a
    // request with anything unexpected native; an undefined dispatch flag is
    // never false. Null until the first notification; CHANGED once an open
    // flag was not a boolean, which ends replacement as a changed store does.
    const CHANGED = {};
    let mirroredStatus = null;
    // What a notification is expected to carry, for diagnostics.
    const EXPECTED = {open: v => typeof v === "boolean", flags: Number.isInteger,
        dispatch: v => typeof v === "boolean", key: v => typeof v === "string"};
    const typeName = v => v === null ? "null" :
        ["undefined", "boolean", "number", "string"].includes(typeof v) ? typeof v : "other";
    // Unknown until Steam's first notification on the notification path.
    const statusUnknown = () => !fromStore && mirroredStatus === null;
    // On the notification path, reuse the gap listener itself. Steam may
    // have queued a newer status for exactly that listener at installation.
    const updateLaunch = Number.isFinite(adoptOpenMs) && adoptOpenMs > 0;
    let subscription, inheritedListener, legacyWatcher, expectedRestoreKey, updateSuperseded = false;
    function retireWatcher(entry) {
        if (root[HANDOFF] === entry) delete root[HANDOFF];
        const watcher = entry?.subscription;
        if (entry && typeof entry === "object") entry.subscription = null;
        try {
            if (typeof watcher === "function") watcher();
            else watcher?.unregister?.();
        } catch (_) { /* A retired watcher no longer owns the shared record. */ }
    }
    {
        const handed = root[HANDOFF];
        if (handed !== undefined) {
            const watcher = handed?.subscription;
            const age = Number.isFinite(handed?.at) ? now() - handed.at : NaN;
            // Older bridges could snapshot "closed" before the queued reopen
            // reached them. Only a close observed by the gap watcher can
            // authorize suppression. Otherwise wait for Steam's next status.
            const known = handed?.open === true || (handed?.open === false && handed.observed === true);
            const updating = updateLaunch && age >= 0 && age <= HANDOFF_MS;
            if (updating && !fromStore && watcher && typeof handed.receive === "function") {
                delete root[HANDOFF];
                handed.subscription = null;
                inheritedListener = handed;
                handed.receive = onStatus;
                subscription = watcher;
                root.clearTimeout(handed.timer);
            } else if (updating && !fromStore && watcher && typeof handed.open === "boolean") {
                // Older callbacks write only while this record is published.
                // Keep it through installation, until our first status or ready frame.
                legacyWatcher = handed;
            } else retireWatcher(handed);
            if (updating) {
                // The last status can still say closed. Keep the expected
                // overlay separate from the overlay in that snapshot.
                if (handed.reopening === true) expectedRestoreKey = handed.restoreKey;
                if (!fromStore && known)
                    mirroredStatus = {open: handed.open, flags: handed.flags, dispatch: handed.dispatch, key: handed.key};
                // A close or owner change while neither bridge was active
                // ends this handoff, just as it would after installation.
                const live = fromStore ? nativeStatus() : null;
                updateSuperseded = handed.superseded === true ||
                    (handed.retryOwner != null && (!handed.open || handed.key !== handed.retryOwner)) ||
                    (live?.open && expectedRestoreKey != null && live.key !== expectedRestoreKey) ||
                    (fromStore && handed.open === true && (!live.open || live.key !== handed.key));
            }
        }
    }
    // An old watcher cannot tell us whether its closed snapshot predates
    // a reopen. New watchers distinguish a hand-back from an idle update.
    const mayReopen = !!legacyWatcher || inheritedListener?.reopening === true;
    function nativeStatus() {
        // VRKeyboardStatus also contains initial text. Read only these raw metadata fields.
        if (testStore) {
            const s = store.VRKeyboardStatus;
            return {open: s.bIsOpen, key: s.sOverlayKey, dispatch: s.bDispatchEventsToSteamVR,
                flags: s.bMinimal ? 13 : 0};
        }
        if (fromStore) {
            const s = store.m_VRKeyboardState;
            if (typeof s?.m_bIsOpen !== "boolean") throw Error("steam-status-changed");
            return {open: s.m_bIsOpen, key: s.m_sOpenForOverlayKey,
                dispatch: s.m_bDispatchEventsToSteamVR, flags: s.m_eVRKeyboardFlags};
        }
        if (mirroredStatus === CHANGED) throw Error("steam-status-changed");
        return mirroredStatus || {open: false, key: "", dispatch: false, flags: 0};
    }
    // Window-level hooks; each owner keeps its own, and each provider API is
    // hooked once for all the owners that share it.
    const hooks = [], owners = [], apis = new Map();
    // Windows opened after installation whose hooks failed: they stay native.
    const refused = new WeakSet();
    const externalHide = keyboardApi?.Hide;
    // Frame-local windows: Gamescope app windows, and games Steam runs locally,
    // whose window overlay is named after their app ID (docked, pinned or theater).
    const LOCAL_KEY = /^(?:gamescope\.gamescope-[0-9]+(?:\.window\.[0-9]+)?|valve\.steam\.desktopgame\.[0-9]+)$/;
    // Flags are Steam's integer bit field; any other value has no bits set.
    const flag = (s, bit) => Number.isInteger(s.flags) && (s.flags & bit) !== 0;
    const localTarget = s => externalSupported && s.dispatch === false && s.flags === 13 &&
        typeof s.key === "string" && LOCAL_KEY.test(s.key) && typeof externalHide === "function";
    // The keyboard button pressed while a game streamed with Steam Link has focus asks through the
    // streaming client's own overlay. The helper only takes such a request while that client's typing
    // channel is connected; its text never goes through Steam, so the session needs neither Steam's
    // keyboard nor SteamVR's keyboard session.
    const STREAM_KEY = "steamlink_openvr-overlay";
    const streamTarget = s => externalSupported && s.dispatch === true && flag(s, 1) &&
        s.key === STREAM_KEY && typeof externalHide === "function";
    const externalTarget = s => localTarget(s) || streamTarget(s);
    let preparedExternal = null, externalRestore = null, handoff = null;
    const localFrames = new Map();
    function selectedFrame() {
        const f = root.vrFrameStore?.activeFrame;
        if (!f || !Number.isSafeInteger(f.frameID)) return null;
        return {id: f.frameID, visible: f.isVisible === true,
            keys: Array.from(f.steamUIVROverlayKeysInPages || []).filter(key => ownSteam(key))};
    }
    function hook(object, key, wrap, undo = hooks) {
        const descriptor = Object.getOwnPropertyDescriptor(object, key), original = object[key];
        if (typeof original !== "function" || descriptor && !descriptor.configurable && !descriptor.writable)
            throw Error("steam-hook-readonly");
        const replacement = wrap(original);
        Object.defineProperty(object, key, {configurable: true, writable: true, value: replacement});
        undo.push(() => {
            if (object[key] !== replacement) return;
            if (descriptor) Object.defineProperty(object, key, descriptor);
            else delete object[key];
        });
        return original;
    }
    const ownSteam = key => typeof key === "string" && (key === "valve.steam.gamepadui.main" ||
        key === "valve.steam.gamepadui.barpopup" || key.startsWith("valve.steam.gamepadui.appoverlay."));
    let native = nativeStatus(), previousOpen = native.open, previousKey = native.key;
    // An already-open native session normally stays native. After an in-app
    // update, the outgoing version's cleanup can leave Steam's keyboard open
    // for its own request; only that handoff adopts it, within a short window.
    const adoptUntil = updateLaunch && !updateSuperseded ? now() + adoptOpenMs : 0;
    let ignoreOpen = native.open && !adoptUntil, rawDeadline = native.open ? adoptUntil : 0, restoringUntil = 0;
    // That handed-back session is no button press, however long taking it over
    // takes; it is marked when it opens, not when it is acquired.
    let handedBack = native.open && !!adoptUntil;
    // Presentation fallback belongs to one observed handoff, not every Show
    // during the adoption window. Later owner changes or explicit user intent
    // invalidate it even if the overlay key is unchanged.
    let updateCloseKey = handedBack ? native.key : null;
    let updateCloseSeen = handedBack;
    let displacedUpdateOpen = false;
    function supersedeUpdatePresentation() {
        updateCloseKey = null;
        updateCloseSeen = updateSuperseded = true;
        handedBack = false;
    }
    function finishLegacyWatch() {
        if (!legacyWatcher) return;
        const entry = legacyWatcher;
        legacyWatcher = null;
        if (root[HANDOFF] === entry && entry.open === true) {
            if (!mirroredStatus?.open || entry.key !== mirroredStatus.key) {
                supersedeUpdatePresentation();
                ignoreOpen = true;
            }
            mirroredStatus = {open: true, flags: entry.flags, dispatch: entry.dispatch, key: entry.key};
        } else mirroredStatus = null;
        retireWatcher(entry);
    }
    let restoringOwner = null, restoringExternalKey, restoreTimer;
    let logical = null, closingNative = false, deadline = 0, request = 1, acknowledged = 0;
    let expectedClose = null;
    let eventSequence = 0;
    const events = [];
    // Each status diagnostic is recorded once per install.
    const noted = new Set();
    // On the old interface, the latest notification waits to be compared with
    // the store until Steam's handler has had its turn, which may come before
    // or after our callback. notifiedOpen is the open flag last notified, so a
    // change of it tells which of the two ran first.
    let statusCheck = null, notifiedOpen = native.open;
    function note(code) {
        if (noted.has(code)) return;
        noted.add(code);
        record(code);
    }
    function record(code) {
        events.push({id: ++eventSequence, request, code});
        if (events.length > 32) events.shift();
    }
    let lease = 0, progress = -1, disposed = false, inspecting = false, interceptedShow = false;
    // Steam's keyboard is closing at our request; until it has, it stays
    // transparent, or Steam paints real keys that the next Show can flash.
    let closingUntil = 0, closingKey = null;
    let lastClock = now(), lastStep = now(), lastInspection = now(), timer;
    const oldWindowShow = windowApi.ShowWindow;
    const style = win.document.createElement("style");
    style.setAttribute("data-framekeyboard-native", "1");
    style.textContent = ":root, body { opacity: 0 !important; pointer-events: none !important; }";
    let styled = false;
    function setHidden(hidden) {
        if (hidden && !styled) { win.document.documentElement.appendChild(style); styled = true; }
        if (!hidden && styled) { style.remove(); styled = false; }
    }
    const fresh = () => !disposed && now() < lease;
    function editingDocument(manager) {
        const d = manager.m_ownerWindow?.document;
        return d && typeof d.execCommand === "function" &&
            typeof d.getSelection?.()?.modify === "function" &&
            typeof d.defaultView?.KeyboardEvent === "function" &&
            d.queryCommandSupported?.("insertText") && d.queryCommandSupported?.("delete") ? d : null;
    }
    // Rich-text fields, such as a game's notes in its Steam overlay, are
    // contenteditable elements; Steam's field checks apply to them unchanged.
    const editableIn = (e, d) => e?.isConnected && e.ownerDocument === d && !e.disabled && !e.readOnly &&
        (e.tagName === "TEXTAREA" || e.tagName === "INPUT" &&
            ["text", "search", "password", "tel", "url"].includes(e.type) || e.isContentEditable === true);
    // A Steam manager can expose both a DOM field and a direct callback.
    // The focused field's type governs either route; its value is private.
    function passwordFocused(owner) {
        const element = owner.manager.m_ownerWindow?.document?.activeElement;
        return element?.tagName === "INPUT" && element.type === "password";
    }
    const passwordRequest = key => owners.some(o => o.key === key && passwordFocused(o));
    function routeFor(owner) {
        const m = owner.manager;
        if (owner.document?.visibilityState === "hidden") return null;
        if (typeof m.m_ActiveElementProps?.onTextEntered === "function") return {kind: "callback"};
        const d = owner.document;
        if (!d || m.m_ownerWindow?.document !== d) return null;
        const e = d.activeElement;
        const ref = m.m_currentVirtualKeyboardRef || m.m_lastActiveVirtualKeyboardRef;
        if (editableIn(e, d) && typeof ref?.BIsElementValidForInput === "function" &&
            (owner.focusRefs.get(ref) === e || ref.BIsElementValidForInput() === true) && (m.m_currentVirtualKeyboardRef ||
                typeof ref.SetAsCurrentVirtualKeyboardTarget === "function"))
            return {kind: "dom", element: e, ref};
        // A button can summon the panel without a field. Such a session can
        // navigate this window but never sends text to global compositor focus.
        return !m.m_currentVirtualKeyboardRef && !m.m_ActiveElementProps ? {kind: "dashboard"} : null;
    }
    const routeReady = owner => !!routeFor(owner);
    // Only a retained textarea can hold a line break; a changed element is a new request.
    const multiline = session => session?.route?.kind === "dom" &&
        (session.route.element?.tagName === "TEXTAREA" || session.route.element?.isContentEditable === true);
    function sendDom(session, text, key) {
        const d = session.owner.document, element = session.route.element;
        if (!key) {
            // With no field, ordinary typing has no recipient. Never queue it
            // for a later field or forward it to a background application.
            return !element || d.execCommand("insertText", false, text) === true;
        }
        if (text === "VKClose") { releaseLogical(false); return true; }
        // Shift+Enter is a paragraph break. The page sees a shifted Enter, as
        // chat entries that submit only on a plain Enter expect.
        const shift = text === "ShiftEnter";
        if (shift && !multiline(session)) return false;
        if (shift) text = "Enter";
        const codes = {Backspace: 8, Enter: 13, Tab: 9, ArrowLeft: 37, ArrowUp: 38,
            ArrowRight: 39, ArrowDown: 40};
        if (!(text in codes)) return false;
        if (element && text === "Enter" && !shift && session.props?.onEnterKeyPress != null) {
            const enter = session.props.onEnterKeyPress;
            const action = typeof enter === "function" ? enter.call(session.props) : enter;
            if (passwordFocused(session.owner)) return false;
            if (!action) return true;
            if (action === "VKClose") { releaseLogical(false); return true; }
            if (action !== "Enter") return false;
        }
        const target = element || d.activeElement || d.body;
        const event = type => new d.defaultView.KeyboardEvent(type,
            {key: text, code: text, keyCode: codes[text], which: codes[text], shiftKey: shift,
                bubbles: true, cancelable: true});
        const accepted = target.dispatchEvent(event("keydown"));
        try {
            if (!accepted || element && d.activeElement !== element) return true;
            if (passwordFocused(session.owner)) return false; // keydown may have changed the type.
            if (text === "Tab") {
                const items = [...d.querySelectorAll("input,textarea,button,a[href],[tabindex]")]
                    .filter(e => !e.disabled && e.tabIndex >= 0 && e.getClientRects().length)
                    .sort((a, b) => (a.tabIndex || Infinity) - (b.tabIndex || Infinity));
                const next = items[(items.indexOf(d.activeElement) + 1) % items.length];
                next?.focus();
            } else if (element) {
                if (text === "Backspace") d.execCommand("delete", false, null);
                else if (text.startsWith("Arrow")) {
                    const backward = text === "ArrowLeft" || text === "ArrowUp";
                    d.getSelection().modify("move", backward ? "backward" : "forward",
                        text === "ArrowLeft" || text === "ArrowRight" ? "character" : "line");
                } else if (text === "Enter") {
                    if (element.tagName === "TEXTAREA") d.execCommand("insertText", false, "\n");
                    else if (element.isContentEditable === true)
                        d.execCommand(shift ? "insertLineBreak" : "insertParagraph", false, null);
                    else if (!shift) element.form?.requestSubmit?.();
                }
            }
            return true;
        } finally { target.dispatchEvent(event("keyup")); }
    }
    function potential(s) {
        // Each value must have the type Steam's store gives it: an undefined
        // dispatch flag is never false, and never ignored for the flags' sake.
        return externalTarget(s) || typeof s.dispatch === "boolean" && Number.isInteger(s.flags) &&
            ownSteam(s.key) && !passwordRequest(s.key) && (s.dispatch === false || flag(s, 1)) &&
            owners.some(o => o.key === s.key && routeReady(o));
    }
    function candidate(s) {
        if (externalTarget(s)) return preparedExternal?.key === s.key ? preparedExternal : null;
        if (!potential(s)) return null;
        const choices = owners.filter(o => {
            if (o.key !== s.key) return false;
            const route = routeFor(o);
            return route && (route.kind !== "callback" ||
                typeof o.manager.m_fnVROnTextEnteredOverride === "function");
        });
        return choices.length === 1 ? choices[0] : null;
    }
    const targetOf = manager => manager.m_currentVirtualKeyboardRef || manager.m_ActiveElementProps || null;
    function fieldRequest(s) {
        const owner = candidate(s), intent = owner?.fieldIntent;
        return owner && !owner.external && intent && now() < intent.until &&
            intent.target === targetOf(owner.manager) ? owner : null;
    }
    function buttonRequest(s) {
        if (externalTarget(s)) return true;
        const owner = candidate(s);
        // Dashboard buttons bypass the field manager. A retained field reference
        // can be stale after returning from an app, so it is not proof of focus.
        return owner?.fieldHook && !fieldRequest(s);
    }
    function blocking() {
        // Without a known status, Steam's keyboard may be open: leave it alone.
        if (statusUnknown() && !logical) return false;
        return fresh() && !restoringUntil && (now() < closingUntil || !ignoreOpen &&
            (logical || !native.open || potential(native) && now() < rawDeadline));
    }
    function restoreWindow() {
        setHidden(false);
        if (interceptedShow && native.open) oldWindowShow.call(windowApi);
        interceptedShow = false;
    }
    function unsubscribe() {
        if (typeof subscription === "function") subscription();
        else subscription?.unregister?.();
        subscription = null;
        inheritedListener = null;
    }
    function finishRestore(success) {
        const owner = restoringOwner;
        restoringOwner = null;
        restoringUntil = 0;
        root.clearTimeout(restoreTimer);
        if (disposed) unsubscribe();
        if (owner) record(success ? "restore-complete" : "restore-failed");
        if (owner && !success) owner.setOpen.call(owner.manager, false);
    }
    function checkRestore(final = false) {
        if (!restoringOwner) return;
        const status = nativeStatus();
        if (status.open && status.key === restoringOwner.key) finishRestore(true);
        else if (status.open || final || now() >= restoringUntil) finishRestore(false);
    }
    function releaseLogical(restore, closeNative = true,
        reason = restore ? "release-fallback" : "release-dismissed") {
        const session = logical;
        // Expiry runs before ordinary competing-owner inspection, and disposal
        // may precede a status callback. Always check the current provider here.
        try { native = nativeStatus(); } catch (_) {
            // Unknown presentation cannot authorize Show/Hide. Still release
            // our retained manager even if Steam's status interface changed.
            native = {open: false};
            restore = closeNative = false;
        }
        if (restore && session && !session.owner.external &&
            session.owner.document?.visibilityState === "hidden") {
            restore = closeNative = false;
            reason = "owner-hidden";
        } else if (restore && session?.route?.kind === "dom") {
            const current = routeFor(session.owner);
            // The manager can already own a new password field by its callback
            // or current validated ref. Reopen Steam without reinstalling the old ref.
            const privateTarget = passwordFocused(session.owner) && (current?.kind === "callback" ||
                current?.kind === "dom" && current.ref === session.owner.manager.m_currentVirtualKeyboardRef);
            if (!privateTarget && (current?.kind !== "dom" || current.element !== session.route.element ||
                targetOf(session.owner.manager) !== session.target)) {
                // Blur can precede Steam clearing its ref, even on expiry or
                // helper shutdown. Do not revive that field or hide a newer one.
                restore = closeNative = false;
                reason = "target-cleared";
            }
        }
        logical = null;
        handoff = null;
        expectedClose = null;
        closingNative = false;
        acknowledged = 0;
        ++request;
        ignoreOpen = true;
        if (!restore) interceptedShow = false;
        if (session && closeNative && !restore && native.open) {
            closingUntil = now() + REQUEST_MS;
            closingKey = native.key;
        } else restoreWindow();
        if (!session) return;
        if (restore && native.open && native.key !== session.owner.key) {
            record("competing-owner");
            if (!session.owner.external) session.owner.setOpen.call(session.owner.manager, false);
            preparedExternal = null;
            return;
        }
        record(reason);
        if (session.owner.external) {
            // A stream selected by click has no native guard to restore it.
            if (restore && !session.owner.clickOnly) {
                externalRestore = {key: session.owner.key, request};
                // The helper can acknowledge its guard before Steam reports Show.
                restoringExternalKey = session.owner.key;
                restoringUntil = now() + REQUEST_MS;
            } else if (!restore && closeNative) session.owner.hide.call(keyboardApi);
            preparedExternal = null;
        } else if (restore &&
            (!session.target || targetOf(session.owner.manager))) {
            // Preserve the field while the exact owning window's original provider opens again.
            restoringUntil = now() + REQUEST_MS;
            restoringOwner = session.owner;
            // Disposal removes the hooks and regular timer. This bounded check
            // still clears a failed restore without touching a newer provider.
            restoreTimer = root.setTimeout(() => {
                try { checkRestore(true); } catch (_) { finishRestore(false); }
            }, REQUEST_MS);
            session.owner.show.call(session.owner.api);
            oldWindowShow.call(windowApi);
        } else {
            // A missing field cannot justify closing another provider's newer
            // native request while fallback withdraws the old session.
            if (closeNative && (!restore || !native.open || native.key === session.owner.key))
                session.owner.hide.call(session.owner.api);
            // Hide can fail or complete asynchronously. An already-open native
            // keyboard for this owner must retain its ordinary Steam state.
            let status;
            try { status = nativeStatus(); } catch (_) { /* Ownership must still be released. */ }
            if (!status?.open || status.key !== session.owner.key)
                session.owner.setOpen.call(session.owner.manager, false);
        }
    }
    function begin(owner) {
        updateCloseKey = null;
        updateCloseSeen = true;
        const route = owner.external ? null : routeFor(owner);
        // Steam clears its current ref on X. Restore only its own still-valid
        // last field, in response to this new explicit native summon.
        if (route?.kind === "dom" && !owner.manager.m_currentVirtualKeyboardRef)
            route.ref.SetAsCurrentVirtualKeyboardTarget();
        const frame = selectedFrame();
        logical = {owner, target: owner.external ? owner.key : targetOf(owner.manager),
            props: owner.manager?.m_ActiveElementProps, route, frame: frame?.id};
        handoff = null;
        if (owner.external && !owner.stream && frame?.visible && frame.keys.length === 0) {
            localFrames.delete(frame.id);
            localFrames.set(frame.id, owner.key);
            if (localFrames.size > 16) localFrames.delete(localFrames.keys().next().value);
        }
        ++request;
        record("begin");
        acknowledged = 0;
        deadline = now() + REQUEST_MS;
        closingNative = !!native.open;
        expectedClose = !native.open || owner.external ? null : {owner, request};
        owner.fieldIntent = null;
        if (!owner.external) owner.setOpen.call(owner.manager, true);
        // Window.HideWindow leaves dashboard scene/hit geometry alive and can
        // trigger focus-driven reopening. Close presentation through its provider.
        if (native.open) owner.hide.call(owner.external ? keyboardApi : owner.api);
    }
    // The user clicked the streamed game while our panel was showing. Steam sends no keyboard request
    // for that click, and with its own keyboard closed nothing follows SteamVR's focus either, so
    // typing follows the click here. A hidden panel is never opened this way.
    function followStream() {
        // Starting a stream session suppresses Steam's window. Wait for
        // confirmation when its native input surface may still be open.
        if (mayReopen && statusUnknown()) return;
        if (!externalSupported || typeof externalHide !== "function" || !fresh() || native.open ||
            closingNative || restoringUntil || restoringOwner || handoff || logical?.owner.stream) return;
        if (logical) releaseLogical(false, false, "owner-changed");
        ignoreOpen = false;
        preparedExternal = null;
        begin({external: true, stream: true, clickOnly: true, key: STREAM_KEY, api: keyboardApi, hide: externalHide});
    }
    function inspect() {
        if (inspecting || disposed) return;
        inspecting = true;
        try {
            const time = now();
            lastInspection = time;
            if (time - lastClock > LEASE_MS || time < lastClock) lease = 0;
            lastClock = time;
            if (win.closed || root.g_PopupManager.GetPopupForVROverlayKey("valve.steam.gamepadui.keyboard") !== popup)
                throw Error("steam-popup-changed");
            rescan();
            native = nativeStatus();
            if (!native.open || native.key !== closingKey || (closingUntil && passwordRequest(native.key)))
                closingUntil = 0;
            checkRestore();
            if (!restoringOwner && restoringUntil && (native.open || time >= restoringUntil)) {
                restoringUntil = 0;
                restoringExternalKey = undefined;
            }
            if (!native.open && !restoringUntil) ignoreOpen = false;
            const newOpen = native.open && (!previousOpen || native.key !== previousKey);
            if (displacedUpdateOpen && (!native.open || newOpen)) {
                displacedUpdateOpen = false;
                ignoreOpen = false;
            }
            // A queued close or owner change can arrive on the transferred
            // listener before the successor's first ready frame.
            if (handedBack && !logical && (!native.open || newOpen)) supersedeUpdatePresentation();
            if (newOpen) {
                if (!updateCloseSeen && time < adoptUntil && expectedRestoreKey != null &&
                    native.key !== expectedRestoreKey) {
                    supersedeUpdatePresentation();
                    ignoreOpen = true;
                }
                handedBack = time < adoptUntil && !updateSuperseded;
                rawDeadline = Math.max(time + REQUEST_MS, handedBack ? adoptUntil : 0);
                if (handedBack && !updateCloseSeen) {
                    updateCloseKey = native.key;
                    updateCloseSeen = true;
                }
            } else if (!native.open) handedBack = false;
            if (!native.open || updateCloseSeen && native.key !== updateCloseKey) updateCloseKey = null;
            previousOpen = native.open;
            previousKey = native.key;
            const frame = selectedFrame();
            if (logical && frame && logical.frame != null && logical.frame !== frame.id && !native.open) {
                // Frame selection can leave a hidden Steam input active in its
                // document. It is not the typing owner after an app switch.
                const key = frame.keys.length === 1 ? frame.keys[0] : localFrames.get(frame.id);
                releaseLogical(false, false, "owner-changed");
                if (fresh() && frame.visible && key) {
                    handoff = {key, frame: frame.id, until: time + REQUEST_MS};
                    ignoreOpen = false;
                }
            }
            if (handoff) {
                if (!fresh() || time >= handoff.until || native.open)
                    handoff = null;
                else if (handoff.previous != null) {
                    // Visibility and selected-tab metadata arrive separately.
                    // Stop old input immediately, then wait within the same
                    // bounded handoff for the new visible selected frame.
                    if (frame?.visible && frame.id !== handoff.previous) {
                        const key = frame.keys.length === 1 ? frame.keys[0] : localFrames.get(frame.id);
                        handoff = key ? {...handoff, key, frame: frame.id, previous: null} : null;
                    }
                } else if (!frame?.visible || frame.id !== handoff.frame) handoff = null;
            }
            if (handoff && ownSteam(handoff.key) && !passwordRequest(handoff.key)) {
                const choices = owners.filter(o => o.key === handoff.key && routeReady(o));
                if (choices.length === 1) begin(choices[0]);
            }
            if (logical && !logical.owner.external && logical.owner.document?.visibilityState === "hidden") {
                const previous = logical.frame;
                releaseLogical(false, false, "owner-hidden");
                if (fresh() && previous != null)
                    handoff = {previous, until: time + REQUEST_MS};
            }
            if (logical) {
                if (!fresh() || time >= deadline && acknowledged !== request) {
                    releaseLogical(true, true, fresh() ? "request-timeout" : "lease-expired");
                } else if (!logical.owner.external && (logical.privateHandoff || passwordFocused(logical.owner)) &&
                    (!native.open || native.key === logical.owner.key)) {
                    // Finish consuming our physical Hide before reopening Steam.
                    // Once private, this generation may never be acknowledged.
                    logical.privateHandoff = true;
                    if (!closingNative || (!native.open && !expectedClose)) releaseLogical(true);
                } else if (newOpen && !closingNative && acknowledged === request && buttonRequest(native)) {
                    // The resident panel is already open, even if its previous app
                    // was closed. Consume this button toggle across supported owners.
                    // Its own code lets a panel held by Keep open close too.
                    releaseLogical(false, true, "button-toggle");
                } else if (newOpen && !closingNative && fieldRequest(native)) {
                    const owner = fieldRequest(native), previous = logical.owner;
                    logical = null;
                    expectedClose = null;
                    preparedExternal = null;
                    if (!previous.external && previous !== owner)
                        previous.setOpen.call(previous.manager, false);
                    begin(owner);
                    record("target-changed");
                } else if (native.open && (native.key !== logical.owner.key || !potential(native))) {
                    // A different provider can open before our close acknowledgement.
                    // Its native session must survive; never reopen the old owner over it.
                    const previous = logical.owner;
                    logical = null;
                    expectedClose = null;
                    if (!previous.external && native.key !== previous.key)
                        previous.setOpen.call(previous.manager, false);
                    closingNative = false;
                    acknowledged = 0;
                    ++request;
                    record("competing-owner");
                    ignoreOpen = true;
                    preparedExternal = null;
                } else if (closingNative) {
                    if (!native.open && !expectedClose) closingNative = false;
                } else if (newOpen) {
                    const owner = candidate(native);
                    const changedTarget = owner !== logical.owner ||
                        owner && !owner.external && targetOf(owner.manager) !== logical.target;
                    if (changedTarget) {
                        const previous = logical.owner;
                        logical = null;
                        expectedClose = null;
                        if (!previous.external && previous !== owner)
                            previous.setOpen.call(previous.manager, false);
                        if (owner) begin(owner);
                        else { acknowledged = 0; ++request; ignoreOpen = true; }
                    } else {
                        // Native presentation is closed, so the next same-target
                        // native button Show toggles our resident panel off.
                        releaseLogical(false, true, "button-toggle");
                    }
                } else if (logical.owner.external) {
                    // Gamescope input stays on the existing local libei/Unicode backend.
                } else {
                    const m = logical.owner.manager;
                    // React can replace props after every character while the field
                    // reference stays stable. Refresh callbacks without retargeting.
                    logical.props = m.m_ActiveElementProps;
                    const target = targetOf(m), route = routeFor(logical.owner);
                    if (!target && target !== logical.target || logical.route?.kind === "dom" &&
                        (!route || route.kind === "dashboard")) {
                        // Field loss proves only that Steam no longer owns
                        // this target. It cannot authorize libei input into
                        // whichever local app currently has compositor focus.
                        releaseLogical(false, true, "target-cleared");
                    } else if (!route || route.kind === "callback" &&
                        typeof m.m_fnVROnTextEnteredOverride !== "function") {
                        releaseLogical(true);
                    } else if (target !== logical.target || route.kind !== logical.route?.kind ||
                        route.element !== logical.route?.element) {
                        logical.target = target;
                        logical.route = route;
                        ++request;
                        acknowledged = 0;
                        deadline = time + REQUEST_MS;
                        record("target-changed");
                    }
                }
            } else if (native.open && !ignoreOpen && !restoringUntil) {
                const owner = candidate(native);
                if (fresh() && owner && time < rawDeadline) {
                    // begin() clears the field intent that tells the two apart.
                    const button = buttonRequest(native);
                    begin(owner);
                    // A panel held open by Keep open treats this press as closing it.
                    // An update's handed-back session is no press: the successor
                    // already shows itself and would close both keyboards.
                    if (button && !handedBack) record("button-summon");
                    handedBack = false;
                }
                // The incoming app renews the lease only after its first frame.
                else if (!fresh() && handedBack && time < adoptUntil) { /* Wait for the first ready frame. */ }
                else if (!fresh() || !potential(native) || time >= rawDeadline) ignoreOpen = true;
            }
            // A local-app candidate first needs its asynchronous recovery guard.
            // Only an explicit guard refusal may take its presentation-only path.
            if (!externalTarget(native)) closeUpdatePresentation();
            // A show can arrive before its native status. Replay it when that
            // request falls back, even if we never acquired a logical session.
            if (blocking()) setHidden(true);
            else restoreWindow();
        } finally { inspecting = false; }
    }
    // Compares the latest notification with the store, on the timer and at
    // least STATUS_CHECK_MS after it arrived, when Steam's handler has run in
    // either order. A difference counts only if it is still there a tick later
    // with no newer notification; one that has gone says which order this
    // Steam uses, if the store already matched when the notification arrived.
    function checkStatus(time) {
        if (!statusCheck || time - statusCheck.at < STATUS_CHECK_MS) return;
        let s;
        try { s = nativeStatus(); } catch (_) { statusCheck = null; return; }
        const {status} = statusCheck;
        const differs = Object.keys(EXPECTED).filter(field => EXPECTED[field](status[field]) &&
            s[field] !== status[field]);
        if (!differs.length) {
            if (statusCheck.order) note(`status-order-${statusCheck.order}`);
            statusCheck = null;
        } else if (!statusCheck.again) statusCheck.again = true;
        else {
            for (const field of differs) note(`status-differs-${field}${status.open === false ? "-closed" : ""}`);
            statusCheck = null;
        }
    }
    function idle() {
        return !logical && !native.open && !handoff && !preparedExternal && !externalRestore &&
            !restoringOwner && !restoringUntil && !expectedClose && !closingNative && !interceptedShow;
    }
    function closeUpdatePresentation() {
        if (logical || updateCloseKey == null || !native.open || native.key !== updateCloseKey ||
            !fresh() || typeof externalHide !== "function") return;
        updateCloseKey = null;
        // A legacy handoff may already describe a different overlay. Only
        // close a presentation from a provider we can still identify.
        if (!owners.some(owner => owner.key === native.key) && !externalTarget(native)) return;
        if (passwordRequest(native.key)) return; // Even an update leaves this keyboard with Steam.
        handedBack = false;
        ignoreOpen = true;
        closingUntil = now() + REQUEST_MS;
        closingKey = native.key;
        record("update-native-close");
        externalHide.call(keyboardApi);
    }
    function snapshot() {
        const eligible = !!logical && !closingNative && !ignoreOpen;
        // Keep the app's Focus mode and dictation holds off while Steam's
        // physical close/restore notifications catch up with a private hand-back.
        const returningPassword = !!logical?.privateHandoff || (!!restoringOwner && passwordFocused(restoringOwner));
        // Null until Steam reports whether it has an open keyboard.
        const steam = statusUnknown() && !logical ? null :
            !logical && !!native.open && ignoreOpen && now() >= closingUntil;
        return {version: VERSION, request, open: returningPassword || !!logical || !!native.open || !!handoff,
            eligible, idle: idle(), steam: returningPassword || steam,
            active: eligible && acknowledged === request && fresh(),
            local: !!logical?.owner.external && !logical.owner.stream,
            stream: !!logical?.owner.stream, multiline: multiline(logical),
            external: logical?.owner.external ? {key: logical.owner.key, request} : null,
            externalCandidate: handoff && !native.open && externalSupported &&
                LOCAL_KEY.test(handoff.key) ?
                {key: handoff.key, flags: 13, request, requireActive: true} :
                !logical && !ignoreOpen && native.open && externalTarget(native) &&
                fresh() && now() < rawDeadline ? {key: native.key, flags: native.flags, request} : null,
            externalRestore, events: events.slice()};
    }
    function dispose(restore = true) {
        if (disposed) return;
        // Before a first status or ready frame, the old listener can still
        // be the only recipient of a queued change. Leave it for the retry.
        const pendingLegacy = legacyWatcher && root[HANDOFF] === legacyWatcher;
        if (pendingLegacy) {
            // An explicit field request can supersede the handoff without
            // changing the overlay key the legacy watcher will report.
            if (native.open && !updateSuperseded) legacyWatcher.retryOwner ??= native.key;
            else legacyWatcher.superseded = true;
            legacyWatcher = null;
        }
        lease = 0;
        const ownerKey = logical?.owner.key ?? restoringOwner?.key ?? restoringExternalKey ??
            (handedBack ? native.key : undefined);
        let entry;
        try {
            let closeNative = true;
            if (restore === false) {
                // Update cleanup can race a new owner's native request. Release
                // our logical flag without hiding that unrelated presentation.
                try {
                    const current = nativeStatus();
                    closeNative = !current.open || current.key === logical?.owner.key;
                } catch (_) { closeNative = false; }
            }
            // Show can queue a notification for just the listeners present
            // at the call. Subscribe before giving the request back to Steam.
            if (!fromStore && !pendingLegacy) entry = handOver(ownerKey);
            releaseLogical(restore !== false, closeNative);
            restoreWindow();
        } finally {
            disposed = true;
            root.clearInterval(timer);
            // Observe a pending restore until its bounded check completes. A
            // later summon for this owner must cancel cleanup before another
            // bridge can take it over and close native again.
            if (!restoringOwner) unsubscribe();
            else if (!subscription) checkRestore(true);
            // The store can be sampled directly after the provider call.
            if (fromStore) entry = handOver(ownerKey);
            // Release can skip a blurred field, or a previous frame may
            // already be restoring it. Preserve an unresolved retry as well.
            if (entry) {
                entry.reopening = !!restoringUntil || (mayReopen && statusUnknown());
                // With nothing open or being restored, any later Show is a
                // new request, even if it reaches a transferred listener.
                if (!entry.open && !entry.reopening) entry.superseded = true;
            }
            for (const owner of owners) undoAll(owner.hooks);
            for (const shared of apis.values()) undoAll(shared.hooks);
            undoAll(hooks);
        }
    }
    // Leaves the last known status for a successor, as after an in-app update,
    // which would otherwise not know a keyboard handed back to Steam is open.
    // An updating successor can take over the subscription. Otherwise it
    // expires after HANDOFF_MS. Only the current receiver sees each event.
    function handOver(ownerKey) {
        // An installation that never acquired a session can return the same
        // listener to the gap, including callbacks still queued for it.
        const reuse = inheritedListener && subscription && !logical && !restoringOwner;
        let status;
        try {
            if (statusUnknown() && !reuse) return;
            status = nativeStatus();
        } catch (_) { return; }
        if (typeof keyboardApi?.RegisterForStatus !== "function" || typeof status.open !== "boolean") return;
        // A failed install can be retried before any request was acquired.
        // Keep its cancellation until we have a new session of our own.
        const cancelled = updateLaunch && ownerKey == null &&
            (updateSuperseded || (!status.open && !statusUnknown()));
        // Steam may already own the open keyboard. Remember that window
        // before the watcher overwrites the snapshot with a later Show.
        const openKey = status.open ? status.key : undefined;
        const restoreKey = ownerKey ?? openKey ?? (statusUnknown() ? expectedRestoreKey : undefined);
        const entry = reuse ? inheritedListener : {};
        Object.assign(entry, status, {at: now(), observed: false, restoreKey,
            superseded: cancelled || (status.open && restoreKey != null && status.key !== restoreKey)});
        const withdraw = () => retireWatcher(entry);
        try {
            entry.receive = status => {
                if (root[HANDOFF] !== entry || typeof status.open !== "boolean") { withdraw(); return; }
                if ((entry.open && !status.open) || (status.open && restoreKey != null && status.key !== restoreKey))
                    entry.superseded = true;
                Object.assign(entry, status, {at: now(), observed: true});
            };
            if (reuse) {
                entry.subscription = subscription;
                subscription = inheritedListener = null;
            } else entry.subscription = keyboardApi.RegisterForStatus(statusListener(entry));
            root[HANDOFF] = entry;
            entry.timer = root.setTimeout(withdraw, HANDOFF_MS);
            return entry;
        } catch (_) { withdraw(); }
    }
    function undoAll(undo) {
        for (const step of undo.reverse()) step();
        undo.length = 0;
    }
    // Hooks one Steam window's keyboard manager, if it is one of ours. Steam
    // also creates windows after installation, such as a game's overlay when
    // the game starts; inspect() adopts those and drops closed ones.
    function adopt(manager) {
        const api = manager.m_ownerWindow?.SteamClient?.OpenVR?.Keyboard;
        const key = manager.m_Instance?.GetVROverlayKey?.();
        if (!ownSteam(key) || typeof api?.Show !== "function" || typeof api?.Hide !== "function" ||
            typeof manager.SetVRKeyboardOpenForThisInstance !== "function") return;
        // Owners sharing a provider call its original Show and Hide, never
        // another owner's hook.
        let shared = apis.get(api);
        const first = !shared;
        if (first) shared = {show: api.Show, hide: api.Hide, users: 0, hooks: []};
        const owner = {manager, api, key, document: editingDocument(manager), focusRefs: new WeakMap(),
            show: shared.show, hide: shared.hide, hooks: []};
        try {
            hookOwner(owner);
            if (first) hookProvider(api, shared.hooks);
        } catch (error) {
            undoAll(owner.hooks);
            if (first) undoAll(shared.hooks);
            throw error;
        }
        if (first) apis.set(api, shared);
        ++shared.users;
        owners.push(owner);
    }
    // A closed window: end what its owner holds, then remove its hooks, and
    // its provider's once no other owner uses it.
    function drop(owner) {
        if (logical?.owner === owner) releaseLogical(false, false, "owner-hidden");
        if (restoringOwner === owner) finishRestore(false);
        if (expectedClose?.owner === owner) expectedClose = null;
        undoAll(owner.hooks);
        owners.splice(owners.indexOf(owner), 1);
        const shared = apis.get(owner.api);
        if (shared && --shared.users === 0) {
            undoAll(shared.hooks);
            apis.delete(owner.api);
        }
    }
    // Each overlay key must keep exactly one owner, so a window Steam closed
    // goes before one it opened under the same key is adopted.
    function rescan() {
        const live = steamManagers();
        for (const owner of owners.slice())
            if (!live.includes(owner.manager) || owner.manager.m_ownerWindow?.closed) drop(owner);
        for (const manager of live) {
            if (manager.m_ownerWindow?.closed || refused.has(manager) || owners.some(o => o.manager === manager))
                continue;
            // Installation refuses unhookable windows outright. A later one is
            // left to Steam, with its partial hooks undone, rather than ending
            // replacement for every other window.
            try { adopt(manager); } catch (_) { refused.add(manager); }
        }
    }
    function hookOwner(owner) {
        const {manager} = owner, d = owner.document;
        if (d && typeof d.addEventListener === "function" && typeof d.removeEventListener === "function" &&
            typeof manager.SetVirtualKeyboardActiveRef === "function") {
            // Steam's shared-context predicate can consult the wrong document.
            // Associate a ref only when Steam selects it synchronously inside
            // this owner's actual DOM focus/click event. Never infer it from polling.
            const focused = event => { owner.focusEvent = event; };
            d.addEventListener("focus", focused, true);
            d.addEventListener("click", focused, true);
            owner.hooks.push(() => {
                d.removeEventListener("focus", focused, true);
                d.removeEventListener("click", focused, true);
                owner.focusEvent = null;
            });
            hook(manager, "SetVirtualKeyboardActiveRef", original => function(ref, ...args) {
                const event = owner.focusEvent, e = event?.target;
                if (event?.eventPhase && e === d.activeElement && editableIn(e, d) &&
                    ref && typeof ref === "object") owner.focusRefs.set(ref, e);
                return original.call(this, ref, ...args);
            }, owner.hooks);
        }
        if (typeof manager.SetVirtualKeyboardShownInternal === "function") {
            owner.fieldHook = true;
            hook(manager, "SetVirtualKeyboardShownInternal", original => function(open, ...args) {
                // A popup can request focus before Steam reports the new owner.
                // Until then, acquiring the old window would hide the popup's keyboard.
                if (open && handedBack && !logical && native.key !== owner.key) {
                    displacedUpdateOpen = true;
                    ignoreOpen = true;
                }
                supersedeUpdatePresentation();
                if (open && targetOf(this))
                    owner.fieldIntent = {target: targetOf(this), until: now() + REQUEST_MS};
                else if (!open) owner.fieldIntent = null;
                return original.call(this, open, ...args);
            }, owner.hooks);
        }
        owner.setOpen = hook(manager, "SetVRKeyboardOpenForThisInstance", original => function(open) {
            if (!open && logical?.owner.manager === this) {
                // Consume exactly the close reaction caused by this request's
                // Hide. Keep acquisition pending if status arrives first.
                // Steam's reaction follows its store, so on the older interface
                // the store already says closed here. Our notification callback
                // can run before or after Steam's handler; both orders occur.
                // So on the notification path the mirror may still show the
                // keyboard open, or already closed: the close is ours either way.
                if (closingNative && expectedClose?.owner === owner &&
                    expectedClose.request === request &&
                    (!fromStore || !nativeStatus().open)) {
                    expectedClose = null;
                    inspect();
                    return;
                }
                // Steam has independently closed its field. Never restore it.
                releaseLogical(false, false, "steam-closed");
            }
            return original.call(this, open);
        }, owner.hooks);
        owner.keyDown = hook(manager, "HandleVirtualKeyDown", original => function(...args) {
            if (logical?.owner.manager === this && fresh()) return;
            return original.apply(this, args);
        }, owner.hooks);
    }
    function onStatus(status, count) {
        if (legacyWatcher) {
            retireWatcher(legacyWatcher);
            legacyWatcher = null;
        }
        // Diagnostics, without values: an argument count other than six,
        // a value of an unexpected type, by field and type name, and, where
        // the old interface's store exists, a field that still differs from
        // the store once Steam's handler has had its turn (checkStatus),
        // marked when the notification was a close, and which of the two
        // ran first. Steam's handler may run before or after this callback.
        if (count !== 6) note(`status-arguments-${count < 6 ? count : "more"}`);
        for (const field in EXPECTED)
            if (!EXPECTED[field](status[field])) note(`status-shape-${field}-${typeName(status[field])}`);
        if (!fromStore) mirroredStatus = typeof status.open === "boolean" ? status : CHANGED;
        else {
            let s = null;
            try { s = nativeStatus(); } catch (_) { /* A changed store is inspect()'s to handle. */ }
            const changed = typeof status.open === "boolean" && status.open !== notifiedOpen;
            statusCheck = {status, at: now(), again: false,
                order: changed && s ? s.open === status.open ? "steam-first" : "bridge-first" : null};
            if (typeof status.open === "boolean") notifiedOpen = status.open;
        }
        // A Show that Steam made for this notification may have run before
        // it, where Steam's handler runs first; it was then judged on the
        // previous status and may be held back.
        // A changed interface ends replacement and gives that Show back,
        // leaving Steam's keyboard as Steam has it.
        const replay = mirroredStatus === CHANGED && !fromStore && interceptedShow && !disposed;
        try { if (disposed) checkRestore(); else inspect(); } catch (_) { dispose(); }
        if (replay) oldWindowShow.call(windowApi);
    }
    function hookProvider(api, undo) {
        hook(api, "Show", original => function(...args) {
            // The first provider Show may itself be the delayed update
            // hand-back. Only later Shows supersede that observed handoff;
            // an explicit field request already invalidates it above.
            if (updateCloseSeen || now() >= adoptUntil) supersedeUpdatePresentation();
            return original.apply(this, args);
        }, undo);
        hook(api, "Hide", original => function(...args) {
            supersedeUpdatePresentation();
            if (logical?.owner.api === this) releaseLogical(false);
            return original.apply(this, args);
        }, undo);
    }
    try {
        for (const manager of managers) adopt(manager);
        if (!owners.length) throw Error("steam-target-restoration-unavailable");
        // With the dashboard closed, a Steam overlay keeps SteamVR's input
        // focus, and its gamepad navigation takes DOM focus from the field we
        // hold, after which Steam drops it. Steam replays that focus whenever its
        // keyboard opens or closes, giving gamepad focus to the element under
        // the laser, or the tree's first. And a controller button finds no
        // navigation item focused, the field being none, so the tree takes focus
        // to its first visible element; in passthrough the trigger that presses
        // Full Keyboard's keys is such a button. Skip those steps for a tree
        // holding our field. Without these hooks the field is lost there as before.
        const holds = tree => {
            const element = logical?.route?.kind === "dom" ? logical.route.element : null;
            return !!element && tree?.Root?.Element?.contains?.(element) === true;
        };
        const gamepad = root.vrGamepadInput;
        for (const name of ["FocusItemUnderMouse", "TakeFocusIfNothingIsFocused"]) {
            if (typeof gamepad?.[name] !== "function" || !Object.isExtensible(gamepad)) continue;
            try {
                hook(gamepad, name, original => function(tree, ...args) {
                    if (holds(tree)) return;
                    return original.call(this, tree, ...args);
                });
            } catch (_) {}
        }
        // Every navigation tree shares the null tree's class.
        const navTree = gamepad?.m_NullNavTree && Object.getPrototypeOf(gamepad.m_NullNavTree);
        if (typeof navTree?.TakeFocus === "function") {
            try {
                hook(navTree, "TakeFocus", original => function(...args) {
                    const element = logical?.route?.element;
                    // Focus already elsewhere, as after a click, is Steam's to move.
                    if (holds(this) && element.ownerDocument?.activeElement === element) return false;
                    return original.apply(this, args);
                });
            } catch (_) {}
        }
        for (const name of ["ShowWindow", "BringToFront"]) hook(windowApi, name, original => function(...args) {
            try { inspect(); if (blocking()) { interceptedShow = true; return; } }
            catch (_) { dispose(); }
            return original.apply(this, args);
        });
        if (!subscription && typeof keyboardApi?.RegisterForStatus === "function")
            subscription = keyboardApi.RegisterForStatus(statusListener({receive: onStatus}));
        // One line per install says which source is in use, and so which
        // interface the user's Steam has.
        record(fromStore ? "status-store" : "status-notification");
        inspect();
        timer = root.setInterval(() => {
            try {
                const time = now();
                checkStatus(time);
                // Keep the independent 50 ms watchdog. Only an idle full scan
                // can be coalesced with a recent helper/event inspection. Lease
                // expiry must still remove suppression at the ordinary deadline.
                if (!idle() || time < lastClock || (styled && !fresh()) ||
                    time - lastInspection >= IDLE_INSPECT_MS) inspect();
                if (!fresh() && now() - lastStep > 1500) dispose();
            } catch (_) { dispose(); }
        }, 50);
    } catch (error) { dispose(); throw error; }
    return {
        version: VERSION,
        expired() { return !fresh(); },
        diagnostics() { return {...snapshot(), route: logical?.route?.kind || null,
            nativeOpen: !!native.open, closingNative,
            expectedClose: !!expectedClose, session: !!logical, restoring: !!restoringOwner}; },
        step(frame) {
            if (disposed) return {version: VERSION, unavailable: true};
            lastStep = now();
            try {
                if (frame.ready) finishLegacyWatch();
                if (Number.isSafeInteger(frame.progress) && frame.progress > progress) {
                    progress = frame.progress;
                    lease = frame.ready ? now() + LEASE_MS : 0;
                }
                inspect();
                if (frame.streamClick === true && frame.shown === true) followStream();
                // The streaming client went away during this stream session: nothing is left to
                // type into, which is a cleared target, not a fallback to Steam's keyboard. Native
                // was closed for the session, so no Steam keyboard is ours to close here.
                if (frame.streamGone === request && logical?.owner.stream) {
                    releaseLogical(false, false, "target-cleared");
                }
                if (externalRestore && frame.externalRestored === externalRestore.request) externalRestore = null;
                if (frame.fallback && frame.fallbackRequest === request) releaseLogical(true);
                if (snapshot().eligible && fresh() && frame.ack === request &&
                    (acknowledged === request || now() < deadline)) {
                    if (acknowledged !== request) record("acknowledged");
                    acknowledged = request;
                }
                inspect();
                return snapshot();
            } catch (_) { dispose(); return {version: VERSION, unavailable: true}; }
        },
        send(generation, text, key = false) {
            inspect();
            if (!snapshot().active || generation !== request || typeof text !== "string" ||
                text.length > 8192 || typeof key !== "boolean" || key &&
                !["Backspace", "Enter", "ShiftEnter", "Tab", "ArrowLeft", "ArrowRight", "ArrowUp", "ArrowDown",
                    "VKClose"].includes(text))
                return false;
            const session = logical, manager = session.owner.manager;
            if (session.owner.stream) {
                // The helper types into the stream itself. Only the close key ends the session here.
                if (key && text === "VKClose") { releaseLogical(false); return true; }
                return false;
            }
            if (session.owner.external || key && text === "ShiftEnter" && !multiline(session)) return false;
            const previous = manager.m_fnVROnTextEnteredOverride;
            if (session.route?.kind !== "callback") {
                const ok = sendDom(session, text, key);
                inspect();
                return ok;
            }
            const targetText = session.props?.onTextEntered;
            if (typeof targetText !== "function") return false;
            // The renderer's override can call VRKeyboard.SendText, which requires
            // an open native session. Keep Enter/Done handling in the manager, but
            // dispatch this one call only to its retained field callback.
            let refused = false;
            const override = value => {
                if (passwordFocused(session.owner)) { refused = true; return; }
                return targetText(value);
            };
            manager.m_fnVROnTextEnteredOverride = override;
            try {
                if (key) session.owner.keyDown.call(manager, text, false);
                else override(text);
            }
            finally {
                if (manager.m_fnVROnTextEnteredOverride === override)
                    manager.m_fnVROnTextEnteredOverride = previous;
            }
            inspect();
            return !refused;
        },
        dismiss(generation) {
            inspect();
            if (!snapshot().active || generation !== request) return false;
            releaseLogical(false);
            inspect();
            return true;
        },
        prepareExternal(generation, key, guarded = true) {
            inspect();
            const pending = snapshot().externalCandidate;
            if (!pending || pending.request !== generation || pending.key !== key) return snapshot();
            if (guarded === false) {
                closeUpdatePresentation();
                // A stream the helper cannot type into, as without Streaming
                // support, stays Steam's: shown now, not at the request deadline.
                if (key === STREAM_KEY) ignoreOpen = true;
                inspect();
                return snapshot();
            }
            preparedExternal = {external: true, stream: key === STREAM_KEY, key, api: keyboardApi,
                hide: externalHide};
            if (handoff && !native.open) begin(preparedExternal);
            inspect();
            return snapshot();
        },
        dispose,
    };
})(receiver => {
    // Steam can keep this callback across an update. Create it outside
    // installNativeBridge so replacing receiver.receive releases the old
    // installation and its windows. Never forward initial text or app ID.
    return (...args) => receiver.receive(
        {open: args[0], flags: args[1], dispatch: args[4], key: args[5]}, args.length);
})
