"use strict";
const assert = require("node:assert/strict");
const fs = require("node:fs");
const vm = require("node:vm");
const factory = vm.runInNewContext(fs.readFileSync(process.argv[2], "utf8"));
const MAIN = "valve.steam.gamepadui.main";
const EVENT_CODES = new Set(["begin", "acknowledged", "release-dismissed", "release-fallback",
    "competing-owner", "target-changed", "target-cleared", "lease-expired", "request-timeout",
    "steam-closed", "restore-complete", "restore-failed", "owner-changed", "owner-hidden", "button-toggle",
    "button-summon", "update-native-close", "status-store", "status-notification",
    "status-order-bridge-first", "status-order-steam-first",
    // Status diagnostics: a field of an unexpected type, by type name; a field
    // that differs from the old interface's store, marked on a close; and an
    // argument count other than six.
    ...Object.entries({open: "undefined null number string other", flags: "undefined null boolean number string other",
        dispatch: "undefined null number string other", key: "undefined null boolean number other"})
        .flatMap(([field, types]) => types.split(" ").map(type => `status-shape-${field}-${type}`)),
    ...["open", "flags", "dispatch", "key"].flatMap(field => [`status-differs-${field}`, `status-differs-${field}-closed`]),
    ..."0 1 2 3 4 5 more".split(" ").map(count => `status-arguments-${count}`)]);
const nativeSource = fs.readFileSync(require("node:path").join(__dirname, "../src/native_replacement.cpp"), "utf8");
const sessionCodes = nativeSource.match(/const char\* session_code\([\s\S]*?\n\}/)?.[0];
assert(sessionCodes, "native session-code parser anchor must match the production function");
assert.deepEqual([...sessionCodes.matchAll(/"([a-z0-9-]+)"/g)].map(m => m[1]).sort(), [...EVENT_CODES].sort(),
    "JavaScript session diagnostics and the native log allow-list must stay in sync");

function editingFixture(manager) {
    const fields = new Map(), events = [], listeners = {focus: new Set(), click: new Set()};
    const body = {tagName: "DIV", dispatchEvent() { return true; }, focus() { doc.activeElement = body; }};
    const doc = {activeElement: body, body, visibilityState: "visible", defaultView: {KeyboardEvent: class {
        constructor(type, options) { Object.assign(this, {type, defaultPrevented: false}, options); }
        preventDefault() { this.defaultPrevented = true; }
    }}, queryCommandSupported: key => ["insertText", "delete"].includes(key),
        querySelectorAll: () => [...fields.keys()],
        addEventListener(type, fn) { listeners[type].add(fn); },
        removeEventListener(type, fn) { listeners[type].delete(fn); },
        execCommand(command, _ui, text) {
            const e = this.activeElement, f = fields.get(e);
            if (!f || e.disabled || e.readOnly) return false;
            let start = e.selectionStart, end = e.selectionEnd;
            if (command === "delete" && start === end)
                start -= [...f.text.slice(0, start)].at(-1)?.length || 0;
            if (command === "delete") text = "";
            if (command === "insertParagraph" || command === "insertLineBreak") {
                events.push(command); text = "\n";
            }
            f.text = f.text.slice(0, start) + text + f.text.slice(end);
            e.selectionStart = e.selectionEnd = start + text.length;
            events.push("input"); f.onInput?.(); return true;
        }, getSelection() { return {modify(_action, direction, unit) {
            const e = doc.activeElement, f = fields.get(e);
            if (!f) return;
            let pos = e.selectionStart;
            if (unit === "line") pos = direction === "backward" ? 0 : f.text.length;
            else if (direction === "backward") pos -= [...f.text.slice(0, pos)].at(-1)?.length || 0;
            else pos += [...f.text.slice(pos)][0]?.length || 0;
            e.selectionStart = e.selectionEnd = pos;
        }}; }};
    return {doc, events, text: element => fields.get(element).text,
        onInput(element, fn) { fields.get(element).onInput = fn; },
        field(validPredicate = true, focusEvent = true, tagName = "INPUT") {
            const e = {ownerDocument: doc, isConnected: true, tagName,
                type: {INPUT: "search", TEXTAREA: "textarea"}[tagName], isContentEditable: tagName === "DIV",
                disabled: false, readOnly: false, selectionStart: 0, selectionEnd: 0, tabIndex: 0,
                getClientRects: () => [{}],
                dispatchEvent(event) {
                    events.push(event.type + ":" + (event.shiftKey ? "Shift+" : "") + event.key);
                    e.onKeyDown?.(event); return !event.defaultPrevented;
                },
                form: {requestSubmit() { events.push("submit"); }},
                focus() {
                    doc.activeElement = e;
                    const event = {target: e, eventPhase: 1};
                    for (const listener of listeners.focus) listener(event);
                    event.eventPhase = 2; ref.SetAsCurrentVirtualKeyboardTarget(); event.eventPhase = 0;
                }, click() {
                    const event = {target: e, eventPhase: 1};
                    for (const listener of listeners.click) listener(event);
                    event.eventPhase = 2; ref.SetAsCurrentVirtualKeyboardTarget(); event.eventPhase = 0;
                }};
            Object.defineProperty(e, "value", {get() { throw Error("must not read existing field text"); }});
            const props = {BIsElementValidForInput: () => validPredicate && doc.activeElement === e};
            const ref = {BIsElementValidForInput: props.BIsElementValidForInput,
                SetAsCurrentVirtualKeyboardTarget() {
                    manager.m_ActiveElementProps = props; manager.SetVirtualKeyboardActiveRef(ref);
                }};
            fields.set(e, {text: ""});
            if (focusEvent) e.focus();
            else { doc.activeElement = e; ref.SetAsCurrentVirtualKeyboardTarget(); }
            return e;
        }};
}
// lateWindow: "shared" or "own" adds no second window at install; addWindow()
// opens one later, as Steam does for a game's overlay, sharing the main
// window's keyboard provider or with its own.
// Steam's navigation tree: TakeFocus gives focus to its first visible element.
class NavTree {
    constructor(contains, doc = null) { this.Root = {Element: {contains}}; this.doc = doc; }
    TakeFocus() { if (this.doc) this.doc.activeElement = this.doc.body; return true; }
}
function fixture(open = false, production = false, external = false, sharedApi = false, withDom = false,
    discoveryProbe = false, adoptOpenMs = 0, lateWindow = null, statusOnly = false, registryWithoutStore = false,
    forceNotification = undefined) {
    let time = 0, tick, progress = 0, deferHide = false, deferClose = false, inspectionCalls = 0;
    const pendingCloses = [];
    const timeouts = new Map();
    let nextTimer = 1, showKey = MAIN;
    const calls = [], deliveries = [], wrongTarget = [], nodes = new Set();
    const status = {bIsOpen: open, bMinimal: true, sOverlayKey: MAIN, bDispatchEventsToSteamVR: false};
    Object.defineProperty(status, "sInitialText", {get() { throw Error("must not read field text"); }});
    // Steam's status notification also carries initial field text. The bridge
    // may take the arguments but must never read that one.
    const initialText = new Proxy({}, {get() { throw Error("must not read notification text"); }});
    const controllerText = value => { // Backspace uses Steam's existing ControllerKeyboardSendText mapping.
        root.SteamClient.Input.ControllerKeyboardSendText(value);
    };
    const store = {VRKeyboardStatus: status, controllerText};
    function raw() {
        const value = {m_bIsOpen: status.bIsOpen, m_sOpenForOverlayKey: status.sOverlayKey,
            m_bDispatchEventsToSteamVR: status.bDispatchEventsToSteamVR,
            m_eVRKeyboardFlags: status.bMinimal ? 13 : 0};
        Object.defineProperty(value, "m_sInitialKeyboardText", {get() { throw Error("must not read raw text"); }});
        store.m_VRKeyboardState = value;
    }
    raw();
    const manager = {logicalOpen: open, m_fnVROnTextEnteredOverride() { throw Error("native text route must stay unused"); },
        m_ActiveElementProps: {onTextEntered(value) { deliveries.push(value); }},
        m_Instance: {GetVROverlayKey() { return MAIN; }},
        SetVRKeyboardOpenForThisInstance(value) {
            if (this.logicalOpen === value) return;
            this.logicalOpen = value;
            if (!value) {
                this.m_lastActiveVirtualKeyboardRef = this.m_currentVirtualKeyboardRef;
                this.m_currentVirtualKeyboardRef = null; this.m_ActiveElementProps = null;
            }
        },
        SetVirtualKeyboardHidden() {
            this.m_currentVirtualKeyboardRef = null; this.m_ActiveElementProps = null;
            keyboard.Hide();
        },
        SetVirtualKeyboardShownInternal(open) {
            if (open) keyboard.Show();
            else keyboard.Hide();
        },
        HandleVirtualKeyDown(text) {
            if (text === "Enter" && this.m_ActiveElementProps?.onEnterKeyPress?.() === "VKClose" || text === "VKClose")
                this.SetVirtualKeyboardHidden();
            else { calls.push(text); this.m_fnVROnTextEnteredOverride(text); }
        }};
    const reactions = [];
    // Steam's own handler for one notification: its store, then the reactions
    // the change causes.
    function steamHandles(values) {
        Object.assign(status, values); raw();
        // Steam's MobX reaction runs only when this owner's computed value changes.
        for (const reaction of reactions) {
            const open = status.bIsOpen && status.sOverlayKey === reaction.key;
            if (open === reaction.previous) continue;
            reaction.previous = open;
            if (!open && deferClose)
                pendingCloses.push(() => reaction.manager.SetVRKeyboardOpenForThisInstance(false));
            else reaction.manager.SetVRKeyboardOpenForThisInstance(open);
        }
    }
    const argumentsOf = s => [s.bIsOpen, s.bMinimal ? 13 : 0, initialText, 0, s.bDispatchEventsToSteamVR, s.sOverlayKey];
    function update(values, notify = true) {
        if (notify && bridgeFirst) {
            // Our callback gets each notification before Steam's handler does.
            // A notification caused meanwhile, as by our own Hide, waits for
            // this one to reach both, as Steam queues it.
            turns.push(values);
            if (turning) return;
            turning = true;
            try {
                while (turns.length) {
                    const next = turns.shift();
                    observer(...argumentsOf({...status, ...next}));
                    steamHandles(next);
                    // The bridge's timer can run only after the whole dispatch.
                    tick?.();
                }
            } finally { turning = false; }
            return;
        }
        steamHandles(values);
        if (notify) {
            const args = [status.bIsOpen, status.bMinimal ? 13 : 0, initialText, 0,
                status.bDispatchEventsToSteamVR, status.sOverlayKey];
            // Per subscriber, Steam's handler takes every notification first
            // and ours follow later, each with the values it was sent with.
            if (queueing) queued.push({args, listeners: subscribers.slice()});
            else { observer(...args); tick?.(); }
        }
    }
    const subscribers = [];
    // Each subscriber in the order it subscribed, as Steam calls them.
    const observer = (...args) => { for (const {fn} of subscribers.slice()) fn(...args); };
    let queueing = false, bridgeFirst = false, turning = false;
    const queued = [], turns = [];
    const keyboard = {
        Show() { calls.push("native-show"); if (showKey) update({bIsOpen: true, sOverlayKey: showKey}); },
        Hide() { calls.push("native-hide"); if (!deferHide) update({bIsOpen: false}); },
        // Steam keeps every subscriber: the bridge's own, and a watcher an
        // outgoing bridge leaves for its successor.
        RegisterForStatus(fn) {
            const entry = {fn};
            subscribers.push(entry);
            return {unregister() { const i = subscribers.indexOf(entry); if (i >= 0) subscribers.splice(i, 1); }};
        }
    };
    manager.m_ownerWindow = {SteamClient: {OpenVR: {Keyboard: keyboard}}};
    const oldManager = {...manager};
    const dom = withDom ? editingFixture(manager) : null;
    if (dom) {
        manager.m_ownerWindow.document = dom.doc;
        manager.m_currentVirtualKeyboardRef = null; manager.m_ActiveElementProps = null;
        manager.SetVirtualKeyboardActiveRef = function(ref) { this.m_currentVirtualKeyboardRef = ref; };
    }
    const api = {ShowWindow() { calls.push("window-show"); }, HideWindow() {
        calls.push("window-hide"); update({bIsOpen: false}); update({bIsOpen: true});
    }, BringToFront() { calls.push("focus"); }};
    const oldKey = manager.HandleVirtualKeyDown, oldOpen = manager.SetVRKeyboardOpenForThisInstance;
    const oldShow = api.ShowWindow, oldHide = keyboard.Hide;
    const oldFront = api.BringToFront, oldFieldShow = manager.SetVirtualKeyboardShownInternal;
    const popup = {window: {SteamClient: {Window: api}, document: {
        documentElement: {appendChild(node) { nodes.add(node); }},
        createElement() { return {setAttribute() {}, remove() { nodes.delete(this); }}; }
    }}};
    const root = {SteamClient: {OpenVR: {Keyboard: keyboard}, Input: {
        ControllerKeyboardSendText(value) { wrongTarget.push(value); deliveries.push(value); }
    }}, performance: {now: () => time},
        setInterval(fn) { tick = fn; return 1; }, clearInterval() { tick = null; },
        setTimeout(fn, ms) { const id = nextTimer++; timeouts.set(id, {fn, until: time + ms}); return id; },
        clearTimeout(id) { timeouts.delete(id); },
        SteamUIStore: {WindowStore: {SteamUIWindows: [{VirtualKeyboardManager: manager}]}},
        g_PopupManager: {GetPopupForVROverlayKey() { ++inspectionCalls; return popup; }},
        // Steam's VR gamepad focus: replaying overlay focus gives it to the
        // element under the laser, here the document body, and a tree taking
        // focus for a controller button gives it to its first element, too.
        vrGamepadInput: {FocusItemUnderMouse(tree) {
            if (dom && tree?.Root?.Element?.contains(dom.doc.body)) dom.doc.activeElement = dom.doc.body;
        }, TakeFocusIfNothingIsFocused() {}, m_NullNavTree: new NavTree(() => false)}};
    if (production && !statusOnly || registryWithoutStore) {
        const require = key => key === "store" ? {store} : key === "decoy" ?
            {store: {VRKeyboardStatus: {}}} : {controllerText};
        require.m = {...(discoveryProbe ? {decoy: function() { return "get VRKeyboardStatus()"; }} : {}),
            ...(registryWithoutStore ? {} : {store: function() { return "get VRKeyboardStatus()"; }}),
            keyboard: function() { return "SetVirtualKeyboardShownInternal ControllerKeyboardSendText"; }};
        if (discoveryProbe) require.m.unused = {toString() {
            throw Error("discovery must stop once a valid keyboard store is found");
        }};
        root.webpackChunksteamui = [];
        root.webpackChunksteamui.push = function(chunk) { Array.prototype.push.call(this, chunk); chunk[2](require); };
    }
    const otherKey = "valve.steam.gamepadui.barpopup";
    const other = sharedApi ? {...manager, m_Instance: {GetVROverlayKey() { return otherKey; }},
        m_ActiveElementProps: {onTextEntered(value) { deliveries.push(value); }}} : null;
    if (other) root.SteamUIStore.WindowStore.SteamUIWindows.push({VirtualKeyboardManager: other});
    const lateKey = "valve.steam.gamepadui.appoverlay.1.1";
    let late = null;
    function addWindow() {
        const provider = lateWindow === "own" ? {
            Show() { calls.push("native-show"); update({bIsOpen: true, sOverlayKey: lateKey}); },
            Hide() { calls.push("native-hide"); if (!deferHide) update({bIsOpen: false}); }} : keyboard;
        const added = {...oldManager, logicalOpen: false, m_Instance: {GetVROverlayKey() { return lateKey; }},
            m_ActiveElementProps: {onTextEntered(value) { deliveries.push(value); }},
            m_ownerWindow: {closed: false, SteamClient: {OpenVR: {Keyboard: provider}}}};
        late = {window: {VirtualKeyboardManager: added}, manager: added, provider,
            originals: {open: added.SetVRKeyboardOpenForThisInstance, key: added.HandleVirtualKeyDown,
                show: provider.Show, hide: provider.Hide}};
        root.SteamUIStore.WindowStore.SteamUIWindows.push(late.window);
        reactions.push({manager: added, key: lateKey, previous: false});
        return late;
    }
    function closeWindow() {
        const windows = root.SteamUIStore.WindowStore.SteamUIWindows;
        windows.splice(windows.indexOf(late.window), 1);
        reactions.splice(reactions.findIndex(r => r.manager === late.manager), 1);
        late.manager.m_ownerWindow.closed = true;
        late = null;
    }
    for (const owner of [manager, other].filter(Boolean)) {
        const key = owner.m_Instance.GetVROverlayKey();
        reactions.push({manager: owner, key, previous: open && status.sOverlayKey === key});
    }
    const oldFocus = root.vrGamepadInput.FocusItemUnderMouse;
    let bridge = factory(root, production || statusOnly || registryWithoutStore ? undefined : store, external,
        adoptOpenMs, forceNotification);
    function checkOwnership() {
        const s = bridge.diagnostics();
        assert.equal(wrongTarget.length, 0, "replacement input never reaches the global background-app sink");
        assert(s.events.length <= 32, "session diagnostics have bounded storage");
        let id = 0;
        for (const event of s.events) {
            assert(EVENT_CODES.has(event.code) && Number.isSafeInteger(event.id) && event.id > id &&
                Number.isSafeInteger(event.request) && event.request > 0,
                "session diagnostics contain only ordered fixed codes and numeric metadata");
            assert.deepEqual(Object.keys(event).sort(), ["code", "id", "request"]);
            id = event.id;
        }
        if (s.session || s.restoring) return;
        for (const {manager, key} of reactions)
            assert.equal(manager.logicalOpen, status.bIsOpen && status.sOverlayKey === key,
                "without a session or restore, each Steam flag matches its native owner");
    }
    return {get bridge() { return bridge; },
        // The next version's bridge in the same Steam context, as after an
        // in-app update: on the same interface, or on the notification path.
        successor(adopt, notification = statusOnly) {
            bridge = factory(root, production || notification || registryWithoutStore ? undefined : store, external,
                adopt, notification && !statusOnly ? true : undefined);
            return bridge;
        },
        root, oldFocus, calls, deliveries, wrongTarget, nodes, manager, other, dom, api, keyboard, oldKey, oldOpen, oldHide, oldShow,
        oldFront, oldFieldShow,
        nativeOpen() { return status.bIsOpen; },
        step(ack = 0, ready = true, fallback = false, advance = true, extra = {}) {
            const s = bridge.step({progress: advance ? ++progress : progress, ready, ack, fallback, fallbackRequest: ack,
                ...extra});
            checkOwnership(); return s;
        },
        status(values, notify = true) { update(values, notify); checkOwnership(); },
        // Steam's status notification with the given values, in Steam's order;
        // `count` drops trailing arguments, or adds some, as another interface might.
        // Delivery per subscriber: notifications wait for deliver(), Steam's
        // own handler and reactions having run for all of them.
        perSubscriber(on) { queueing = on; },
        // Delivery with our callback first, then Steam's handler and reactions.
        bridgeFirst(on) { bridgeFirst = on; },
        deliver(originalListeners = false) {
            while (queued.length) {
                const {args, listeners} = queued.shift();
                if (originalListeners) {
                    for (const {fn} of listeners) fn(...args);
                } else observer(...args);
                tick?.();
            }
            checkOwnership();
        },
        notify(open, flags, dispatch, key, count = 6) {
            const args = [open, flags, initialText, 0, dispatch, key, ...Array(Math.max(0, count - 6)).fill(0)];
            observer(...args.slice(0, count)); tick?.(); checkOwnership();
        },
        now() { return time; },
        advance(ms, inspect = true) {
            time += ms;
            for (const [id, timeout] of timeouts) if (time >= timeout.until) {
                timeouts.delete(id); timeout.fn();
            }
            if (inspect) tick?.();
            checkOwnership();
        },
        restoreAs(key) { showKey = key; },
        focusUnderMouse(tree) { root.vrGamepadInput.FocusItemUnderMouse(tree); tick?.(); checkOwnership(); },
        selectFrame(id, keys = []) {
            root.vrFrameStore = {activeFrame: {frameID: id, isVisible: true, steamUIVROverlayKeysInPages: keys}};
        },
        breakStatus() { store.m_VRKeyboardState.m_bIsOpen = undefined; },
        // Sets the store's raw state as Steam's handler would, values as given.
        rawStatus(values) { Object.assign(store.m_VRKeyboardState, values); },
        checkOwnership,
        newTarget() {
            manager.m_currentVirtualKeyboardRef = {};
            manager.m_ActiveElementProps = {onTextEntered(value) { deliveries.push(value); }};
            tick?.();
        },
        deferHide(value) { deferHide = value; },
        deferClose(value) { deferClose = value; },
        flushCloses() { while (pendingCloses.length) pendingCloses.shift()(); tick?.(); },
        alive() { return tick !== null; },
        // The bridge's own subscription, not a hand-off watcher.
        observing() { return subscribers.length > (root.__fullKeyboardNativeStatusV1?.subscription ? 1 : 0); },
        subscribers() { return subscribers.length; }, inspections() { return inspectionCalls; },
        addWindow, closeWindow};
}
{
    const f = fixture(false, true, false, false, false, true);
    f.bridge.dispose();
}
function owned(f) {
    if (typeof f.manager.m_ActiveElementProps?.onTextEntered !== "function") f.newTarget();
    f.step(); f.status({bIsOpen: true}); const s = f.step();
    assert(s.open && s.eligible && !s.active);
    assert(!f.nativeOpen(), "takeover closes native scene, collision and move handle");
    assert(f.step(s.request).active);
    return s.request;
}
function externalOwned(f, key = "gamescope.gamescope-0.window.62") {
    f.step(); f.status({bIsOpen: true, sOverlayKey: key});
    let s = f.step();
    assert(f.nativeOpen() && !s.eligible && s.externalCandidate, "leave native until exact-target guard is armed");
    s = f.bridge.prepareExternal(s.request, s.externalCandidate.key);
    s = f.step();
    assert(s.local && s.eligible && !f.nativeOpen(), "close the complete external native presentation");
    assert(f.step(s.request).active);
    return s.request;
}

// A newer Steam client, seen on Frames after the SteamOS 0.5.10 update, builds
// its interface from Vite modules instead of webpack chunks. The module
// registry that held Steam's shared VR keyboard store is gone there, so the
// bridge takes the same status from Steam's own keyboard notification, the
// channel that updates that store. Only its metadata is kept. Both interface
// builds are supported, picked at run time.
{
    const f = fixture(false, false, false, false, false, false, 0, null, true);
    assert.equal(f.root.webpackChunksteamui, undefined, "the newer interface exposes no module registry");
    assert(f.alive() && f.observing(), "the newer interface installs the bridge without the store");
    const idle = f.bridge.diagnostics();
    assert(!idle.nativeOpen && idle.idle, "before the first notification the keyboard counts as closed");
    const request = owned(f);
    assert(f.step(request).active, "Steam's notification opens a working session");
    assert.equal(f.bridge.send(request, "a"), true, "text reaches the retained field");
    assert(f.step(request).active);
    f.bridge.dispose();
}
// A keyboard Steam opens for an overlay we don't serve stays native.
{
    const f = fixture(false, false, false, false, false, false, 0, null, true);
    f.status({bIsOpen: true, sOverlayKey: "some.other.overlay"});
    const s = f.step();
    assert(f.nativeOpen() && !s.eligible && !f.bridge.diagnostics().session,
        "a keyboard for another overlay is left to Steam");
    f.bridge.dispose();
}
// A Steam keyboard already open when the bridge installs, with no notification
// since: on the notification path its status is unknown, so the bridge neither
// hides nor holds it, with or without an update's adopt window, and doesn't
// report it closed. The store path reads it open and leaves it to Steam.
for (const statusOnly of [true, false]) for (const adopt of [0, 3000]) {
    const name = `${statusOnly ? "notification" : "store"} path, adopt ${adopt}`;
    const f = fixture(true, !statusOnly, false, false, false, false, adopt, null, statusOnly);
    f.newTarget();
    if (!statusOnly && adopt) {
        // The store path adopts it: the reference the hand-off below follows.
        f.step();
        assert(f.step().eligible && !f.nativeOpen(), `${name}: adopted`);
        f.bridge.dispose();
        continue;
    }
    for (let i = 0; i < 4; ++i) {
        f.step();
        f.api.ShowWindow();
        f.api.BringToFront();
        f.advance(60);
    }
    const s = f.step();
    assert.equal(f.nodes.size, 0, `${name}: Steam's keyboard is not made invisible`);
    assert.equal(f.calls.filter(c => c === "window-show").length, 4, `${name}: its Shows pass`);
    assert.equal(f.calls.filter(c => c === "focus").length, 4, `${name}: so does BringToFront`);
    if (statusOnly) {
        assert(!s.eligible && !f.bridge.diagnostics().session && f.nativeOpen() && !f.calls.includes("native-hide"),
            `${name}: no session, and Steam's keyboard stays open`);
        assert.equal(s.steam, null, `${name}: the status is unknown, not closed`);
        // Steam's first notification then decides as for any request: a click
        // in the field takes it over.
        f.status({bIsOpen: true});
        const next = f.step();
        assert(next.eligible && !f.nativeOpen(), `${name}: the first notification decides`);
    } else if (!adopt) assert(s.steam === true && !s.eligible, `${name}: the store reads it open, left to Steam`);
    f.bridge.dispose();
}

// The first request after an install, before any notification. Steam first:
// its Show runs while the status is unknown and passes, then our callback
// takes the request and hides that window again in the same task. Bridge
// first: our callback takes it before Steam's Show, which is held as usual.
{
    const f = fixture(false, false, false, false, false, false, 0, null, true);
    f.newTarget(); f.step();
    f.status({bIsOpen: true}, false);
    f.api.ShowWindow();
    assert(f.calls.includes("window-show"), "Steam first: the first Show passes while the status is unknown");
    f.notify(true, 13, false, MAIN);
    const s = f.step();
    assert(s.eligible && !f.nativeOpen() && f.nodes.size === 1, "and the session hides Steam's window at once");
    f.bridge.dispose();
}
{
    const f = fixture(false, false, false, false, false, false, 0, null, true);
    f.bridgeFirst(true);
    f.newTarget(); f.step();
    f.status({bIsOpen: true});
    f.api.ShowWindow();
    const s = f.step();
    assert(s.eligible && !f.nativeOpen() && !f.calls.includes("window-show"),
        "bridge first: the first request is taken before Steam's Show, which is held");
    f.bridge.dispose();
}
// An in-app update: the outgoing bridge hands the request back to Steam and
// leaves its last known status for the successor. Within the adopt window the
// successor adopts the keyboard as the store path does, also when the outgoing
// bridge read the store and the successor takes the notification path, as the
// developer switch tries on the older interface.
function handedOver(statusOnly, successorNotification) {
    const f = fixture(false, !statusOnly, false, false, false, false, 0, null, statusOnly);
    f.restoreAs(MAIN);
    owned(f);
    f.bridge.dispose();
    assert(f.nativeOpen(), "the outgoing bridge hands the request back to Steam");
    const handed = f.root.__fullKeyboardNativeStatusV1;
    assert(handed?.open === true && handed.key === MAIN && !("text" in handed),
        "it leaves open, flags, dispatch and key, never text");
    return {f, successor: adopt => f.successor(adopt, successorNotification)};
}
for (const [statusOnly, successorNotification, name] of [[true, true, "notification to notification"],
    [false, true, "store to notification"], [false, false, "store to store"]]) {
    const {f, successor} = handedOver(statusOnly, successorNotification);
    f.advance(1000, false);
    successor(3000);
    assert.equal(f.root.__fullKeyboardNativeStatusV1, undefined, `${name}: the successor takes the hand-off`);
    assert.equal(f.subscribers(), 1, `${name}: one status listener serves the successor`);
    newTargetAfterHandBack(f);
    const s = f.step();
    assert(s.eligible && !f.nativeOpen(), `${name}: the successor adopts the handed-back keyboard`);
    assert(f.step(s.request).active, `${name}: and types into it`);
    f.bridge.dispose();
}
function newTargetAfterHandBack(f) {
    // Steam's handed-back field: the hand-back restored it.
    if (!f.manager.m_ActiveElementProps) f.newTarget();
}
// The provider can queue the reopened status for the subscribers present
// at Show. By the time their callbacks run the outgoing bridge is disposed.
for (const originalListeners of [true, false]) {
    const f = fixture(false, false, false, false, false, false, 0, null, true);
    owned(f);
    f.perSubscriber(true);
    f.bridge.dispose();
    assert(f.nativeOpen(), "Steam reopened during disposal");
    f.perSubscriber(false);
    f.deliver(originalListeners);
    assert.equal(f.root.__fullKeyboardNativeStatusV1.open, true, "the watcher caught the queued reopen");
    f.advance(1400, false);
    const start = f.calls.length;
    f.successor(3000);
    newTargetAfterHandBack(f);
    const next = f.step();
    assert.equal(f.calls.slice(start).filter(c => c === "native-hide").length, 1,
        "the successor closes the native scene exactly once");
    assert(!f.nativeOpen() && next.eligible && f.step(next.request).active,
        "the successor takes over without a second button press");
    assert.equal(f.subscribers(), 1, "only the successor remains subscribed");
    f.bridge.dispose();
}
// An older notification-only bridge could miss the reopen and hand over
// its earlier closed snapshot. It is unsafe to hide the native window then.
{
    const {f, successor} = handedOver(true, true);
    const handed = f.root.__fullKeyboardNativeStatusV1;
    handed.open = false;
    delete handed.observed;
    const start = f.calls.length;
    successor(3000);
    const s = f.step();
    f.api.ShowWindow();
    assert(s.steam === null && f.nativeOpen() && !s.eligible && f.nodes.size === 0 &&
        !f.calls.slice(start).includes("native-hide") && f.calls.at(-1) === "window-show",
        "an unconfirmed close leaves the stock keyboard visible and usable");
    f.status({bIsOpen: false});
    assert.equal(f.step().steam, false, "a real close resolves the unknown status");
    owned(f);
    f.bridge.dispose();
}
// Steam can dispatch the next owner's open to the gap watcher and only
// deliver it after installation. A store may already show that new owner.
for (const statusOnly of [true, false]) for (const closed of [false, true]) {
    const {f, successor} = handedOver(statusOnly, statusOnly);
    if (closed) f.status({bIsOpen: false});
    f.advance(1300, false);
    const start = f.calls.length;
    f.perSubscriber(true);
    f.status({bIsOpen: true, sOverlayKey: "other.overlay"});
    f.perSubscriber(false);
    successor(3000);
    f.deliver(true);
    const s = f.step();
    f.api.ShowWindow();
    assert(f.nativeOpen() && s.steam && !s.eligible && f.nodes.size === 0 &&
        !f.calls.slice(start).includes("native-hide") && f.calls.at(-1) === "window-show",
        "a competing keyboard queued across installation stays open and visible");
    assert.equal(f.subscribers(), 1, "one live listener after takeover");
    f.status({bIsOpen: false, sOverlayKey: MAIN});
    f.newTarget();
    owned(f);
    f.bridge.dispose();
    f.advance(61000, false);
    assert.equal(f.subscribers(), 0, "disposal and expiry retire all listeners");
}
// Steam already owns the keyboard when Full Keyboard restarts. A popup
// can replace that window directly, without an intervening close.
for (const source of ["native", "fallback"]) for (const change of ["same", "direct", "delayed", "retry"]) {
    const f = fixture(false, false, false, true, false, false, 0, null, true);
    if (source === "fallback") {
        const request = owned(f);
        f.step(request, true, true);
    } else {
        f.manager.m_ActiveElementProps = {};
        f.step();
        f.manager.SetVirtualKeyboardShownInternal(true);
    }
    assert(f.nativeOpen() && !f.bridge.diagnostics().session && !f.bridge.diagnostics().restoring);
    f.bridge.dispose();
    if (change === "retry") {
        f.successor(3000);
        f.bridge.dispose();
        f.advance(5000, false);
    }
    const start = f.calls.length;
    if (change !== "same") {
        f.other.m_ActiveElementProps = {};
        f.restoreAs(f.other.m_Instance.GetVROverlayKey());
        f.perSubscriber(change === "delayed");
        f.other.SetVirtualKeyboardShownInternal(true);
        f.perSubscriber(false);
    }
    f.successor(3000);
    f.deliver(true);
    const s = f.step();
    if (change === "same") {
        assert(!f.nativeOpen() && s.eligible === (source === "fallback"),
            "the original owner still follows the normal update path");
    } else {
        assert(s.steam && !s.eligible && f.nativeOpen() && !f.nodes.size &&
            !f.calls.slice(start).includes("native-hide"),
            `leave the popup's keyboard visible (${source}, ${change})`);
    }
    f.bridge.dispose();
}
// A later request is not the keyboard that the old bridge restored, even
// when the same owner opens again before the new bridge attaches.
{
    const {f, successor} = handedOver(true, true);
    f.perSubscriber(true);
    f.status({bIsOpen: false});
    f.newTarget();
    f.status({bIsOpen: true, sOverlayKey: MAIN});
    f.perSubscriber(false);
    successor(3000);
    f.deliver(true);
    const s = f.step();
    assert(f.nativeOpen() && s.steam && !s.eligible && f.nodes.size === 0,
        "queued close and reopen for the same owner end adoption");
    f.bridge.dispose();
}
// The new bridge sees the popup's field request before its first ready frame.
// Steam can retire the main field before notifying us that the owner changed.
for (const origin of ["dom", "callback"]) for (const popup of ["native", "supported"]) {
    const f = fixture(false, false, false, true, true, false, 0, null, true);
    if (origin === "dom") {
        f.dom.field();
        domOwned(f);
    } else owned(f);
    f.bridge.dispose();
    f.advance(1400, false);
    const other = editingFixture(f.other);
    f.other.m_ownerWindow = {SteamClient: f.manager.m_ownerWindow.SteamClient, document: other.doc};
    f.restoreAs(f.other.m_Instance.GetVROverlayKey());
    f.successor(3000);
    f.dom.doc.activeElement = f.dom.doc.body;
    const field = other.field(popup === "supported", false);
    const start = f.calls.length;
    f.perSubscriber(true);
    f.other.SetVirtualKeyboardShownInternal(true);
    f.perSubscriber(false);
    const early = f.step();
    assert(!early.eligible && f.nativeOpen() && !f.nodes.size && !f.calls.slice(start).includes("native-hide"),
        `the first ready frame must leave the popup visible (${origin}, ${popup})`);
    f.deliver(true);
    const s = f.step();
    if (popup === "supported") {
        assert(s.eligible && f.step(s.request).active && !f.nativeOpen());
        assert(f.bridge.send(s.request, "popup") && other.text(field) === "popup");
    } else {
        assert(s.steam && !s.eligible && f.nativeOpen() && !f.nodes.size);
        f.status({bIsOpen: false});
        f.restoreAs(MAIN);
        f.dom.field();
        domOwned(f);
    }
    f.bridge.dispose();
}
// The 0.22.0 watcher updates its shared record directly, so its callback
// cannot be redirected.
function legacyHandoff(external = false) {
    const f = fixture(false, false, external, true, false, false, 0, null, true);
    owned(f);
    f.bridge.dispose();
    const key = "__fullKeyboardNativeStatusV1";
    f.root[key].subscription.unregister();
    const old = {open: true, key: MAIN, flags: 13, dispatch: false, at: f.now()};
    f.root[key] = old;
    old.subscription = f.keyboard.RegisterForStatus((open, flags, _text, _app, dispatch, owner) => {
        if (f.root[key] === old) Object.assign(old, {open, flags, dispatch, key: owner});
    });
    return {f, key};
}
for (const change of ["none", "before", "queued", "closed", "live", "retry"]) {
    const {f, key} = legacyHandoff();
    const start = f.calls.length;
    if (change !== "none") {
        f.perSubscriber(change !== "before");
        f.status({bIsOpen: change !== "closed",
            sOverlayKey: change === "retry" ? "valve.steam.gamepadui.barpopup" : "other.overlay"});
        f.perSubscriber(false);
    }
    f.successor(3000);
    f.step(0, false);
    if (change === "retry") {
        f.bridge.dispose();
        f.deliver(true);
        f.advance(5000, false);
        f.successor(3000);
    }
    if (change === "live") f.status({bIsOpen: true, sOverlayKey: "newer.overlay"});
    f.deliver(true);
    const s = f.step();
    const hides = f.calls.slice(start).filter(c => c === "native-hide").length;
    if (change === "none") {
        assert(s.eligible && !f.nativeOpen() && hides === 1, "a valid legacy handoff still works");
    } else {
        assert(!s.eligible && !hides && (change === "closed" || (f.nativeOpen() && !f.nodes.size)),
            "a legacy update must not close a changed owner");
    }
    assert.equal(f.subscribers(), 1, "the legacy watcher retires at takeover");
    assert.equal(f.root[key], undefined);
    f.bridge.dispose();
}
// The first helper sees a new Show on the same overlay but fails before
// Steam delivers its status. The legacy watcher cannot tell the two Shows apart.
for (const change of ["unchanged", "no route", "new field"]) {
    const {f, key} = legacyHandoff();
    f.successor(3000);
    if (change !== "unchanged") {
        if (change === "new field") f.newTarget();
        else f.manager.m_ActiveElementProps = null;
        f.perSubscriber(true);
        f.manager.SetVirtualKeyboardShownInternal(true);
        f.perSubscriber(false);
    }
    const start = f.calls.length;
    f.bridge.dispose();
    f.deliver(true);
    f.advance(5000, false);
    f.successor(3000);
    const s = f.step();
    if (change === "unchanged") {
        assert(s.eligible && !f.nativeOpen(), "a retry can adopt the original legacy request");
    } else {
        assert(s.steam && !s.eligible && f.nativeOpen() && !f.nodes.size &&
            !f.calls.slice(start).includes("native-hide"), `a retry must leave a newer Show native (${change})`);
    }
    assert.equal(f.root[key], undefined);
    assert.equal(f.subscribers(), 1);
    f.bridge.dispose();
}
for (const statusOnly of [true, false]) for (const closed of [true, false]) {
    const {f, successor} = handedOver(statusOnly, statusOnly);
    if (closed) f.status({bIsOpen: false});
    f.status({bIsOpen: true, sOverlayKey: closed ? MAIN : "other.overlay"});
    f.advance(1000, false);
    const start = f.calls.length;
    successor(3000);
    const s = f.step();
    assert(f.nativeOpen() && !s.eligible && f.nodes.size === 0 &&
        !f.calls.slice(start).includes("native-hide"), "a superseding request stays native");
    f.bridge.dispose();
}
// Installation can time out after attaching the bridge but before the
// helper reports availability. Only the original request can be retried.
for (const statusOnly of [true, false]) for (const change of ["none", "owner", "reopened", "during", "queued"]) {
    const {f, successor} = handedOver(statusOnly, statusOnly);
    const start = f.calls.length;
    if (change === "owner") f.status({bIsOpen: true, sOverlayKey: "other.overlay"});
    if (change === "reopened") {
        f.status({bIsOpen: false});
        f.status({bIsOpen: true, sOverlayKey: MAIN});
    }
    successor(3000);
    if (change === "queued") f.perSubscriber(true);
    if (change === "during" || change === "queued")
        f.status({bIsOpen: true, sOverlayKey: "other.overlay"});
    f.perSubscriber(false);
    for (let attempt = 0; attempt < 2; ++attempt) {
        f.bridge.dispose();
        f.deliver(true);
        f.advance(5000, false);
        successor(3000);
        assert.equal(f.subscribers(), 1, "a retry owns just one status listener");
    }
    const s = f.step();
    const hides = f.calls.slice(start).filter(c => c === "native-hide").length;
    if (change === "none") {
        assert(s.eligible && !f.nativeOpen() && hides === 1, "an unchanged request survives a retry");
    } else {
        assert(s.steam && !s.eligible && f.nativeOpen() && f.nodes.size === 0 && hides === 0,
            "a failed helper cannot restore permission to close a superseding keyboard");
    }
    f.bridge.dispose();
}
// Steam's keyboard changes while no bridge is installed: the watcher keeps the
// hand-off current, so a keyboard dismissed in the gap is not adopted.
{
    const {f, successor} = handedOver(true, true);
    f.status({bIsOpen: false});
    assert.equal(f.root.__fullKeyboardNativeStatusV1.open, false, "the watcher records the close");
    f.advance(1000, false);
    successor(3000);
    f.newTarget();
    const s = f.step();
    assert(!s.eligible && !f.bridge.diagnostics().session && !f.nativeOpen(), "nothing is adopted");
    f.api.ShowWindow();
    assert.equal(s.steam, false, "the closed status is known");
    f.bridge.dispose();
}
// A stale hand-off, a malformed one, one outside an update and none at all
// leave the successor with an unknown status: nothing hidden, nothing adopted.
for (const [name, prepare, adopt] of [
    // Older than any update's restart, as when its timer never ran.
    ["stale", f => { f.root.__fullKeyboardNativeStatusV1.at = f.now() - 61000; }, 3000],
    ["malformed", f => { f.root.__fullKeyboardNativeStatusV1.open = "true"; }, 3000],
    ["outside an update", () => {}, 0],
    ["absent, from an older version", f => { delete f.root.__fullKeyboardNativeStatusV1; }, 3000],
]) {
    const {f, successor} = handedOver(true, true);
    prepare(f);
    successor(adopt);
    assert.equal(f.root.__fullKeyboardNativeStatusV1, undefined, `${name}: no hand-off is left behind`);
    f.newTarget();
    f.step(); f.api.ShowWindow();
    const s = f.step();
    assert(!s.eligible && f.nativeOpen() && f.nodes.size === 0 && f.calls.at(-1) === "window-show" && s.steam === null,
        `${name}: Steam's keyboard stays visible and unknown, not adopted`);
    f.bridge.dispose();
}
// The watcher ends by itself when no successor comes.
{
    const {f} = handedOver(true, true);
    assert.equal(f.subscribers(), 1, "only the watcher stays subscribed");
    f.advance(61000, false);
    assert(f.root.__fullKeyboardNativeStatusV1 === undefined && f.subscribers() === 0,
        "after its time it unsubscribes and the hand-off is gone");
}

// Both Steam interface builds are supported, picked at run time on every
// install. Only the store shows a change Steam makes without a notification,
// which tells the two sources apart here.
function seesUnnotifiedOpen(f) {
    f.newTarget(); f.step();
    f.status({bIsOpen: true}, false);
    return f.step().eligible;
}
// Old interface: the module registry reaches Steam's keyboard store, which
// stays the source, as before the notification path existed.
{
    const f = fixture(false, true);
    assert(f.root.webpackChunksteamui, "the old interface has the module registry");
    assert(seesUnnotifiedOpen(f), "old interface: the store is read directly");
    f.bridge.dispose();
    const g = fixture(false, true);
    const request = owned(g);
    assert(g.bridge.send(request, "a") && g.step(request).active, "old interface: a session types");
    g.bridge.dispose();
}
// New interface: no module registry, so the status comes from Steam's
// notification alone.
{
    const f = fixture(false, false, false, false, false, false, 0, null, true);
    assert.equal(f.root.webpackChunksteamui, undefined, "the new interface has no module registry");
    assert(!seesUnnotifiedOpen(f), "new interface: only a notification shows a change");
    f.notify(true, 13, false, MAIN);
    assert(f.step().eligible, "new interface: the notification opens a session");
    f.bridge.dispose();
}
// A registry in which no module holds the store: an interface between the two.
// The notification is Steam's own and feature-checked, so the bridge takes it,
// as on the new interface, rather than refusing replacement.
{
    const f = fixture(false, false, false, false, false, false, 0, null, false, true);
    assert(f.root.webpackChunksteamui && f.alive(), "a registry without the store still installs");
    assert(!seesUnnotifiedOpen(f), "registry without the store: the notification is the source");
    f.notify(true, 13, false, MAIN);
    assert(f.step().eligible, "registry without the store: the notification opens a session");
    f.bridge.dispose();
}

// Each install records which source it uses, once, so a user's log tells
// which interface their Steam has.
for (const [name, f, code] of [
    ["old interface", fixture(false, true), "status-store"],
    ["new interface", fixture(false, false, false, false, false, false, 0, null, true), "status-notification"],
    ["registry without the store",
        fixture(false, false, false, false, false, false, 0, null, false, true), "status-notification"],
]) {
    owned(f);
    const sources = f.step().events.filter(e => e.code === "status-store" || e.code === "status-notification");
    assert.deepEqual(Array.from(sources, e => e.code), [code], `${name}: one line names the source`);
    f.bridge.dispose();
}
// The developer switch takes the notification path on the old interface,
// without consulting its registry. Only an explicit true does.
{
    const f = fixture(false, true, false, false, false, false, 0, null, false, false, true);
    assert(!seesUnnotifiedOpen(f), "the switch reads Steam's notification instead of the store");
    f.notify(true, 13, false, MAIN);
    const s = f.step();
    assert(s.eligible && s.events.some(e => e.code === "status-notification"),
        "the switch's session comes from the notification");
    f.bridge.dispose();
    for (const value of [false, 1, "true"]) {
        const g = fixture(false, true, false, false, false, false, 0, null, false, false, value);
        assert(seesUnnotifiedOpen(g), `the switch stays off for ${JSON.stringify(value)}`);
        g.bridge.dispose();
    }
}

// Status diagnostics name what they saw, never a value: the argument count if
// it is not six, a field of an unexpected type with that type's name, and on
// the old interface a field that still differs from the store once Steam's
// handler has had its turn, marked when the notification was a close. Each is
// recorded once per install, and none changes what the bridge does.
const statusCodes = s => Array.from(s.events, e => e.code).filter(c => c.startsWith("status-") &&
    c !== "status-store" && c !== "status-notification" && !c.startsWith("status-order-"));
const orderCodes = s => Array.from(s.events, e => e.code).filter(c => c.startsWith("status-order-"));
{
    const f = fixture(false, true);
    const request = owned(f);
    f.bridge.send(request, "a");
    f.status({bIsOpen: false});
    f.status({bIsOpen: true, sOverlayKey: "some.other.overlay"});
    f.advance(60); f.advance(60);
    assert.deepEqual(statusCodes(f.bridge.diagnostics()), [], "a notification that matches the store records nothing");
    // Differences that last: the store keeps its state while each notification
    // says otherwise, checked twice, a tick apart.
    const lasting = (...args) => { f.notify(...args); f.advance(60); f.advance(60); };
    lasting(false, 13, false, "some.other.overlay");
    lasting(false, 13, false, MAIN);
    lasting(true, 0, undefined, MAIN, 5);
    lasting(true, 0, undefined, MAIN, 5);
    const s = f.step();
    assert.deepEqual(statusCodes(s), ["status-differs-open-closed", "status-differs-key-closed",
        "status-arguments-5", "status-shape-dispatch-undefined", "status-shape-key-undefined",
        "status-differs-flags"], "each kind is named once, and a close is marked");
    assert(f.alive() && !s.unavailable && f.nativeOpen() && !s.eligible,
        "a difference changes nothing on the old interface");
    f.bridge.dispose();
}
{
    const f = fixture(false, false, false, false, false, false, 0, null, true);
    owned(f);
    f.notify(true, 0, true, "some.other.overlay");
    f.notify(false, null, 1, 7, 7);
    assert.deepEqual(statusCodes(f.step()), ["status-arguments-more", "status-shape-flags-null",
        "status-shape-dispatch-number", "status-shape-key-number"],
        "the new interface has no store to compare, only shapes");
    f.bridge.dispose();
}

// The notification path holds what the store holds: only the open flag must be
// a boolean, and the other values are kept as they arrive, never coerced or
// defaulted. An open with a dispatch flag, flags or key of another type, or
// missing, stays with Steam's keyboard, its window shown, and replacement goes
// on. Coercing a missing dispatch flag to false made such a request eligible.
for (const [name, flags, dispatch, key, count] of [
    ["missing dispatch and key", 13, undefined, undefined, 4],
    ["missing key", 13, false, undefined, 5],
    ["null key", 13, false, null, 6],
    ["dispatch as a number", 13, 0, MAIN, 6],
    ["dispatch as a string", 13, "false", MAIN, 6],
    ["flags as a string", "13", true, MAIN, 6],
    ["flags as a boolean", true, true, MAIN, 6],
    ["fractional flags", 13.5, true, MAIN, 6],
    ["key as an object", 13, false, {toString: () => MAIN}, 6],
]) {
    const f = fixture(false, false, false, false, false, false, 0, null, true);
    f.notify(false, 13, false, MAIN); // Steam's first notification makes the status known.
    f.newTarget();
    f.step();
    // Steam opens its keyboard, its handler first here: its store and reaction,
    // then its window shows, judged on the previous status, then our callback.
    f.status({bIsOpen: true}, false);
    f.api.ShowWindow();
    assert(!f.calls.includes("window-show"), `${name}: the window waits for the status`);
    f.notify(true, flags, dispatch, key, count);
    const s = f.step();
    assert(f.alive() && !s.unavailable && !s.eligible && !f.bridge.diagnostics().session,
        `${name}: the request stays native and replacement goes on`);
    assert(f.nativeOpen() && f.manager.logicalOpen && !f.calls.includes("native-hide"),
        `${name}: Steam's keyboard stays open for its field`);
    assert(f.calls.includes("window-show"), `${name}: the held-back window shows`);
    // Steam closes it the same way: a close is a close, whatever else it carries.
    f.status({bIsOpen: false}, false);
    f.notify(false, undefined, undefined, undefined, 1);
    f.newTarget(); f.step();
    f.status({bIsOpen: true}, false);
    f.notify(true, 13, false, MAIN);
    assert(f.step().eligible, `${name}: the next well-formed request is taken`);
    f.bridge.dispose();
}
// A close with no key, flags or dispatch flag closes the mirror.
{
    const f = fixture(false, false, false, false, false, false, 0, null, true);
    f.step();
    f.status({bIsOpen: true, sOverlayKey: "some.other.overlay"});
    assert(f.bridge.diagnostics().nativeOpen);
    f.status({bIsOpen: false}, false);
    f.notify(false, undefined, undefined, undefined);
    assert(!f.bridge.diagnostics().nativeOpen && f.alive(), "a bare close is a close");
    f.bridge.dispose();
}
// Per subscriber, Steam's handler can take a later notification before ours
// gets an earlier one. On the notification path the mirror then goes through
// the same states, only later: a session is acquired and typed into as when
// notifications interleave.
{
    const f = fixture(false, false, false, false, false, false, 0, null, true);
    f.perSubscriber(true);
    f.newTarget(); f.step();
    f.status({bIsOpen: true});
    assert(!f.step().eligible, "nothing is known before our notification arrives");
    f.deliver();
    const s = f.step();
    assert(s.eligible && !f.nativeOpen() && f.manager.logicalOpen, "the session begins and closes Steam's keyboard");
    assert(f.step(s.request).active && f.bridge.send(s.request, "a"), "and it types, as when they interleave");
    f.bridge.dispose();
}
// On the old interface the store has moved on by then. The earlier
// notification is compared only once a later one has arrived, so it is no
// difference, and the later one shows the store already had it.
{
    const f = fixture(false, true);
    f.perSubscriber(true);
    f.step();
    f.status({bIsOpen: true, sOverlayKey: "some.other.overlay"});
    f.status({bIsOpen: false});
    f.deliver();
    f.advance(60); f.advance(60);
    const s = f.step();
    assert(!statusCodes(s).length && !f.nativeOpen() && f.alive() && !s.eligible,
        "an overtaken notification is no difference");
    f.bridge.dispose();
}
// Which order this Steam uses is recorded once, from a change of the open flag:
// the store already had it when the notification arrived, or it got it later.
// Neither order is a difference.
for (const [delivery, order] of [["interleaved", "status-order-steam-first"],
    ["bridge-first", "status-order-bridge-first"]]) {
    const f = fixture(false, true);
    f.bridgeFirst(delivery === "bridge-first");
    for (let i = 0; i < 3; ++i) {
        f.status({bIsOpen: true, sOverlayKey: "some.other.overlay"}); f.advance(60); f.advance(60);
        f.status({bIsOpen: false, sOverlayKey: MAIN}); f.advance(60); f.advance(60);
    }
    const request = owned(f);
    f.bridge.send(request, "a");
    f.advance(60); f.advance(60);
    const s = f.step();
    assert.deepEqual(orderCodes(s), [order], `${delivery}: the order is recorded once`);
    assert.deepEqual(statusCodes(s), [], `${delivery}: the order is no difference`);
    f.bridge.dispose();
}
// A difference that is gone a tick later is no difference either.
{
    const f = fixture(false, true);
    f.step();
    f.notify(true, 13, false, "some.other.overlay");
    f.advance(60);
    f.status({bIsOpen: true, sOverlayKey: "some.other.overlay"}, false);
    f.advance(60);
    assert.deepEqual(statusCodes(f.step()), [], "a store that catches up within a tick records nothing");
    f.bridge.dispose();
}

// Our callback can also get a notification before Steam's handler does; a
// Frame on the older interface logs this order. Both paths keep the
// named behaviors: a session is acquired and typed into, the close our Hide
// causes keeps Steam's field, a Show is held back for a session and left alone
// for a request that stays native, the keyboard button toggles the panel off,
// and an open flag that is not a boolean still ends replacement.
for (const statusOnly of [false, true]) {
    const path = statusOnly ? "notification path" : "store path";
    const bridgeFirst = () => {
        const f = fixture(false, !statusOnly, false, false, false, false, 0, null, statusOnly);
        f.bridgeFirst(true);
        return f;
    };
    {
        const f = bridgeFirst();
        f.newTarget();
        const request = owned(f);
        assert(f.manager.logicalOpen && f.manager.m_currentVirtualKeyboardRef,
            `${path}: the close our Hide caused keeps Steam's field`);
        assert(f.bridge.send(request, "a") && f.step(request).active && f.deliveries.includes("a"),
            `${path}: the session types`);
        f.api.ShowWindow();
        assert(!f.calls.includes("window-show"), `${path}: Steam's Show is held back during the session`);
        f.status({bIsOpen: true});
        const s = f.step();
        assert(s.events.at(-1).code === "button-toggle" && !s.active && !f.nativeOpen(),
            `${path}: the keyboard button toggles the panel off`);
        f.bridge.dispose();
    }
    {
        const f = bridgeFirst();
        f.newTarget(); f.step();
        f.status({bIsOpen: true, sOverlayKey: "some.other.overlay"});
        f.api.ShowWindow();
        const s = f.step();
        assert(!s.eligible && f.nativeOpen() && f.calls.includes("window-show"),
            `${path}: a request left native shows Steam's keyboard`);
        f.bridge.dispose();
    }
}
{
    const f = fixture(false, false, false, false, false, false, 0, null, true);
    f.bridgeFirst(true);
    f.newTarget(); f.step();
    f.notify(1, 13, false, MAIN);
    f.status({bIsOpen: true}, false);
    f.api.ShowWindow();
    assert(f.step().unavailable && f.nativeOpen() && f.manager.logicalOpen && f.calls.includes("window-show"),
        "bridge first: an open flag that is not a boolean ends replacement and leaves Steam's keyboard working");
}

// Steam's external and stream targets need exactly typed values: a key that
// only turns into a Gamescope window's name, or flags given as a string, stay
// native on either path.
for (const statusOnly of [false, true]) {
    for (const [name, flags, dispatch, key] of [
        ["local key as an object", 13, false, {toString: () => "gamescope.gamescope-0.window.62"}],
        ["stream flags as a string", "1", true, "steamlink_openvr-overlay"],
        ["stream flags as a boolean", true, true, "steamlink_openvr-overlay"],
    ]) {
        const f = fixture(false, !statusOnly, true, false, false, false, 0, null, statusOnly);
        f.step();
        f.status({bIsOpen: true, sOverlayKey: "x"}, false);
        f.rawStatus({m_bIsOpen: true, m_eVRKeyboardFlags: flags, m_bDispatchEventsToSteamVR: dispatch,
            m_sOpenForOverlayKey: key});
        f.notify(true, flags, dispatch, key);
        const s = f.step();
        assert(!s.externalCandidate && !s.eligible && f.alive(), `${statusOnly ? "notification" : "store"}: ${name}`);
        f.bridge.dispose();
    }
}
// An open flag that is not a boolean is a changed interface, as on the store
// path: replacement ends, Steam's keyboard stays as Steam has it, and a window
// Show held back for that notification is given back.
for (const [name, open, count] of [["open as a number", 1, 6], ["open as a string", "true", 6],
    ["no arguments", undefined, 0]]) {
    const f = fixture(false, false, false, false, false, false, 0, null, true);
    f.notify(false, 13, false, MAIN);
    f.newTarget();
    f.step();
    f.status({bIsOpen: true}, false);
    f.api.ShowWindow();
    f.notify(open, 13, false, MAIN, count);
    const s = f.step();
    assert(s.unavailable && !f.alive(), `${name}: replacement ends`);
    assert(!f.bridge.diagnostics().session && f.nativeOpen() && f.manager.logicalOpen &&
        !f.calls.includes("native-hide"), `${name}: Steam's keyboard stays open for its field`);
    assert(f.calls.includes("window-show"), `${name}: the held-back window shows`);
    assert.equal(f.api.ShowWindow, f.oldShow, `${name}: the window hooks are removed`);
}
{
    const f = fixture(false, false, false, false, false, false, 0, null, true);
    f.step();
    f.notify(0, 0, false, MAIN);
    assert(f.step().unavailable && !f.calls.includes("window-show") && !f.nativeOpen(),
        "a changed close ends replacement too, and shows nothing");
}

// A game Steam runs locally names its window overlay after its app ID, docked,
// pinned or in theater mode alike. It is a local target like Gamescope windows.
{
    const f = fixture(false, false, true);
    const request = externalOwned(f, "valve.steam.desktopgame.1671210");
    const s = f.step(request);
    assert(s.local && s.active && s.external.key === "valve.steam.desktopgame.1671210",
           "a local game window becomes a local typing session");
    f.bridge.dispose();
}
for (const key of ["valve.steam.desktopgame.", "valve.steam.desktopgame.12a", "valve.steam.desktopgame.1.window.2",
                   "xvalve.steam.desktopgame.1"]) {
    const f = fixture(false, false, true);
    f.step(); f.status({bIsOpen: true, sOverlayKey: key});
    const s = f.step();
    assert(!s.externalCandidate && !s.eligible && f.nativeOpen(), `${key} stays native`);
    f.bridge.dispose();
}

// A game streamed with Steam Link asks through the streaming client's overlay, with SteamVR
// dispatch. The helper types into the stream itself, so the session is neither local nor a Steam
// field: native is closed like a window's, and nothing is sent through Steam.
{
    const STREAM = "steamlink_openvr-overlay";
    const f = fixture(false, false, true);
    f.step(); f.status({bIsOpen: true, sOverlayKey: STREAM, bDispatchEventsToSteamVR: true});
    let s = f.step();
    assert(f.nativeOpen() && !s.eligible && s.externalCandidate?.key === STREAM,
           "a stream request waits for the helper's guard and typing channel");
    f.bridge.prepareExternal(s.request, s.externalCandidate.key);
    s = f.step();
    assert(s.stream && !s.local && s.eligible && !f.nativeOpen(),
           "a stream session closes the native keyboard and is not a local session");
    s = f.step(s.request);
    assert(s.active && s.stream && s.external.key === STREAM, "the stream session becomes active");
    assert.equal(f.bridge.send(s.request, "a"), false, "stream text never goes through Steam");
    assert.equal(f.bridge.send(s.request, "Backspace", true), false, "nor do its keys");
    assert.equal(f.bridge.send(s.request, "VKClose", true), true, "the close key ends the stream session");
    s = f.step();
    assert(!s.stream && !s.eligible, "the session has ended");
    f.bridge.dispose();
}
// An outgoing bridge can miss Steam's reopen or transfer a listener with
// the reopen still queued. A stream click cannot confirm that Steam closed.
for (const mode of ["legacy", "legacy retry", "queued"]) {
    let f;
    if (mode !== "queued") {
        const handoff = legacyHandoff(true);
        f = handoff.f;
        f.root[handoff.key].open = false;
    } else {
        f = fixture(false, false, true, false, false, false, 0, null, true);
        owned(f);
        f.perSubscriber(true);
        f.bridge.dispose();
        f.perSubscriber(false);
    }
    f.successor(3000);
    if (mode === "legacy retry") {
        f.bridge.dispose();
        f.advance(5000, false);
        f.successor(3000);
    }
    assert.equal(f.step().steam, null);
    const click = () => f.step(0, true, false, true, {streamClick: true, shown: true});
    const start = f.calls.length;
    const s = click();
    f.api.ShowWindow();
    assert(s.steam === null && !s.stream && !s.eligible && f.nativeOpen() && !f.nodes.size &&
        !f.calls.slice(start).includes("native-hide") && f.calls.at(-1) === "window-show",
        `keep Steam visible during an uncertain handoff (${mode})`);
    if (mode === "queued") f.deliver(true);
    f.status({bIsOpen: false});
    const next = click();
    assert(next.stream && f.step(next.request).active, "a click after a confirmed close follows the stream");
    f.bridge.dispose();
}
// A restore can start on the last frame, before the update watcher exists.
// Only the original listeners receive that queued Show notification.
for (const reason of ["fallback", "not ready"]) {
    const f = fixture(false, false, true, false, false, false, 0, null, true);
    const request = owned(f);
    f.perSubscriber(true);
    if (reason === "fallback") f.step(request, true, true);
    else f.step(request, false);
    f.perSubscriber(false);
    assert(f.nativeOpen() && f.bridge.diagnostics().restoring);
    f.bridge.dispose();
    f.deliver(true);
    f.advance(1400, false);
    f.successor(3000);
    assert.equal(f.step().steam, null);
    const click = () => f.step(0, true, false, true, {streamClick: true, shown: true});
    const s = click();
    assert(!s.stream && !s.eligible && f.nativeOpen() && !f.nodes.size,
        `a pending restore must keep Steam visible (${reason})`);
    f.status({bIsOpen: false});
    const next = click();
    assert(next.stream && f.step(next.request).active);
    f.bridge.dispose();
}
// The first open after a pending restore can belong to another window.
// Its notification can cross installation or arrive during a helper retry.
for (const source of ["fallback", "guard", "acknowledged guard"]) for (const retry of [false, true]) {
    const f = fixture(false, false, true, true, false, false, 0, null, true);
    if (source === "fallback") {
        const request = owned(f);
        f.perSubscriber(true);
        f.step(request, true, true);
        f.perSubscriber(false);
    } else {
        const request = externalOwned(f);
        if (source === "acknowledged guard") {
            const restore = f.step(request, true, true).externalRestore;
            f.step(0, true, false, true, {externalRestored: restore.request});
        }
    }
    f.bridge.dispose();
    f.deliver(true);
    if (retry) {
        f.successor(3000);
        f.bridge.dispose();
        f.advance(5000, false);
    }
    const start = f.calls.length;
    f.other.m_ActiveElementProps = {};
    f.other.m_currentVirtualKeyboardRef = {};
    f.restoreAs(f.other.m_Instance.GetVROverlayKey());
    f.perSubscriber(!retry);
    f.other.SetVirtualKeyboardShownInternal(true);
    f.perSubscriber(false);
    f.successor(3000);
    f.deliver(true);
    const s = f.step();
    assert(s.steam && !s.eligible && f.nativeOpen() && !f.nodes.size &&
        !f.calls.slice(start).includes("native-hide"),
        `a pending restore must leave another window native (${source}, retry=${retry})`);
    f.bridge.dispose();
}
// A delayed Show from the expected overlay is still eligible after a retry.
for (const retry of [false, true]) {
    const f = fixture(false, false, true, false, false, false, 0, null, true);
    const key = "gamescope.gamescope-0.window.62";
    externalOwned(f, key);
    f.bridge.dispose();
    if (retry) {
        f.successor(3000);
        f.bridge.dispose();
        f.advance(5000, false);
    }
    f.perSubscriber(true);
    f.status({bIsOpen: true, sOverlayKey: key});
    f.perSubscriber(false);
    f.successor(3000);
    f.deliver(true);
    const s = f.step();
    assert.equal(s.externalCandidate?.key, key);
    f.bridge.prepareExternal(s.request, key);
    const restored = f.step();
    assert(restored.local && f.step(restored.request).active && !f.nativeOpen());
    f.bridge.dispose();
}
// Release checks the field again during shutdown. If it skips Show, a
// stream click must not wait for a native notification that will never come.
for (const loss of ["blur", "hidden"]) {
    const f = fixture(false, false, true, false, true, false, 0, null, true);
    f.dom.field();
    domOwned(f);
    if (loss === "blur") f.dom.doc.activeElement = f.dom.doc.body;
    else f.dom.doc.visibilityState = "hidden";
    const start = f.calls.length;
    f.bridge.dispose();
    assert(!f.nativeOpen() && !f.calls.slice(start).includes("native-show"));
    f.successor(3000);
    f.step();
    const s = f.step(0, true, false, true, {streamClick: true, shown: true});
    assert(s.stream && f.step(s.request).active, `a skipped restore allows a stream click (${loss})`);
    f.bridge.dispose();
}
// No notification yet is normal at startup without a handed-back keyboard.
for (const mode of ["cold", "no record", "idle update"]) {
    const f = fixture(false, false, true, false, false, false, mode === "no record" ? 3000 : 0, null, true);
    if (mode === "idle update") {
        f.status({bIsOpen: false});
        f.bridge.dispose();
        f.successor(3000);
    }
    assert.equal(f.step().steam, null);
    const s = f.step(0, true, false, true, {streamClick: true, shown: true});
    assert(s.stream && f.step(s.request).active, `stream clicks work without a pending reopen (${mode})`);
    f.bridge.dispose();
}
// A click and a keyboard-button request can both route to the same stream.
// Only the button has a native keyboard for the helper's guard to restore.
for (const source of ["field", "idle", "button"]) for (const fallback of [false, true]) {
    const f = fixture(false, false, true, false, false, false, 0, null, true);
    const click = () => f.step(0, true, false, true, {streamClick: true, shown: true});
    if (source === "field") owned(f);
    else if (source === "idle") f.status({bIsOpen: false});
    else {
        f.step();
        f.status({bIsOpen: true, sOverlayKey: "steamlink_openvr-overlay", bDispatchEventsToSteamVR: true});
        const s = f.step();
        f.bridge.prepareExternal(s.request, s.externalCandidate.key);
    }
    const session = source === "button" ? f.step() : click();
    assert(session.stream && f.step(session.request).active && !f.nativeOpen());
    if (fallback) {
        const released = f.step(session.request, true, true);
        assert.equal(!!released.externalRestore, source === "button", "only a guarded request needs recovery");
    }
    f.bridge.dispose();
    f.advance(1400, false);
    f.successor(3000);
    const start = f.step();
    assert(!start.eligible && !f.nativeOpen(), "an update alone cannot resume typing into the stream");
    const next = click();
    if (source === "button") {
        assert(!next.stream && !next.eligible, "a click cannot outrun a guarded native reopen");
        f.status({bIsOpen: false});
        assert(click().stream, "a confirmed close allows the next stream click");
    } else {
        assert(next.stream && f.step(next.request).active, `click resumes typing after update from ${source}`);
    }
    f.bridge.dispose();
}
// A stream selected by click leaves nothing for Steam to reopen. A new
// field can open during the gap and notify only the listener being transferred.
for (const retry of [false, true]) for (const delayed of [false, true]) {
    const f = fixture(false, false, true, false, false, false, 0, null, true);
    const old = owned(f);
    const stream = f.step(old, true, false, true, {streamClick: true, shown: true});
    assert(stream.stream && f.step(stream.request).active);
    f.bridge.dispose();
    assert(!f.nativeOpen());
    if (retry) {
        f.successor(3000);
        f.bridge.dispose();
        f.advance(5000, false);
    }
    // Steam alone can type into this field.
    f.manager.m_ActiveElementProps = {};
    f.manager.m_currentVirtualKeyboardRef = {};
    const start = f.calls.length;
    f.perSubscriber(delayed);
    f.manager.SetVirtualKeyboardShownInternal(true);
    f.perSubscriber(false);
    f.successor(3000);
    f.deliver(true);
    const s = f.step();
    assert(s.steam && !s.eligible && f.nativeOpen() && !f.nodes.size &&
        !f.calls.slice(start).includes("native-hide"),
        `leave a new Steam field usable across installation (retry=${retry}, delayed=${delayed})`);
    f.status({bIsOpen: false});
    f.newTarget();
    owned(f);
    f.bridge.dispose();
}
// Clicking the streamed game sends no keyboard request. With our panel showing, the helper reports the
// click and typing follows it: a Steam session ends as owner-changed and a stream session begins,
// with no native keyboard involved. A hidden panel is never opened by a click.
{
    const f = fixture(false, false, true);
    const old = owned(f);
    let s = f.step(old, true, false, true, {streamClick: true, shown: true});
    assert(s.events.some(e => e.code === "owner-changed") && s.stream && !s.local && s.eligible &&
           s.external.key === "steamlink_openvr-overlay" && !f.nativeOpen(),
           "a click on the stream moves typing from a Steam field to the stream");
    const request = s.request;
    s = f.step(request);
    assert(s.active && s.stream, "the showing panel acknowledges the stream session");
    s = f.step(request, true, false, true, {streamClick: true, shown: true});
    assert(s.request === request && s.active, "another click on the stream keeps the same session");
    assert.equal(f.bridge.send(request, "VKClose", true), true);
    f.bridge.dispose();
}
{
    const f = fixture(false, false, true);
    f.step();
    let s = f.step(0, true, false, true, {streamClick: true, shown: false});
    assert(!s.open && !s.stream && !s.eligible, "a click on the stream never opens a hidden panel");
    s = f.step(0, true, false, true, {streamClick: true, shown: true});
    assert(s.stream && s.eligible, "with the panel held open and no target, the click gives it the stream");
    f.bridge.dispose();
}
{
    // Steam's own keyboard is open for something left native: the click changes nothing.
    const f = fixture(false, false, true);
    f.step(); f.status({bIsOpen: true, sOverlayKey: "some.other.overlay"});
    f.step();
    const s = f.step(0, true, false, true, {streamClick: true, shown: true});
    assert(!s.stream && f.nativeOpen(), "an open native keyboard is left alone");
    f.bridge.dispose();
}
// The streaming client goes away during its session: the session ends as a cleared target, not as a
// fallback that would reopen Steam's keyboard for a stream that is gone. Only the current session counts.
{
    const f = fixture(false, false, true);
    f.step();
    let s = f.step(0, true, false, true, {streamClick: true, shown: true});
    const request = s.request;
    s = f.step(request);
    assert(s.active && s.stream, "a stream session");
    s = f.step(request, true, false, true, {streamGone: request - 1});
    assert(s.active && s.stream, "an older session's report changes nothing");
    s = f.step(request, true, false, true, {streamGone: request});
    assert(!s.stream && !s.eligible && !f.nativeOpen() &&
           s.events.some(e => e.code === "target-cleared") &&
           !s.events.some(e => e.code === "release-fallback"),
           "a stream whose client went away ends as a cleared target");
    f.bridge.dispose();
}
// The helper refuses a stream request while no streaming client is connected: Steam's keyboard keeps it.
{
    const f = fixture(false, false, true);
    f.step(); f.status({bIsOpen: true, sOverlayKey: "steamlink_openvr-overlay", bDispatchEventsToSteamVR: true});
    let s = f.step();
    f.bridge.prepareExternal(s.request, s.externalCandidate.key, false);
    s = f.step();
    assert(!s.stream && !s.eligible && f.nativeOpen(), "a refused stream request stays with Steam's keyboard");
    assert(f.nodes.size === 0 && s.steam, "and Steam's keyboard shows at once, not at the request deadline");
    f.bridge.dispose();
}
// Without SteamVR dispatch, without the minimal flag or from another overlay it is not a stream request.
for (const status of [{sOverlayKey: "steamlink_openvr-overlay", bDispatchEventsToSteamVR: false},
                      {sOverlayKey: "steamlink_openvr-overlay", bDispatchEventsToSteamVR: true, bMinimal: false},
                      {sOverlayKey: "steamlink_openvr-overlay2", bDispatchEventsToSteamVR: true}]) {
    const f = fixture(false, false, true);
    f.step(); f.status({bIsOpen: true, ...status});
    const s = f.step();
    assert(!s.externalCandidate && !s.eligible && f.nativeOpen(), "not a stream request: stays native");
    f.bridge.dispose();
}

// Updating ends the old typing session. It must not summon either keyboard,
// retain Steam's logical-open flag, or deliver work to that retired request.
for (const local of [false, true]) {
    const f = fixture(false, false, local);
    const request = local ? externalOwned(f) : owned(f);
    const shown = f.calls.filter(c => c === "native-show").length;
    f.bridge.dispose(false);
    assert(!f.nativeOpen(), "update shutdown leaves native presentation closed");
    assert(!f.manager.logicalOpen, "update shutdown clears Steam's keyboard-open flag");
    assert.equal(f.calls.filter(c => c === "native-show").length, shown);
    assert(!f.bridge.send(request, "retired input"), "the retired request cannot receive input");
    assert(!f.alive() && !f.observing(), "the outgoing bridge relinquishes its hooks");
    f.bridge.dispose();
    assert(!f.nativeOpen(), "later ordinary cleanup cannot undo update dismissal");
}
{
    const f = fixture(); owned(f);
    f.status({bIsOpen: true, sOverlayKey: "valve.steam.gamepadui.barpopup"}, false);
    f.bridge.dispose(false);
    assert(f.nativeOpen(), "update shutdown cannot close a competing native keyboard");
    assert(!f.manager.logicalOpen, "the outgoing owner still releases its own Steam flag");
}

{
    const f = fixture();
    assert.equal(f.bridge.diagnostics().idle, true, "a closed bridge explicitly identifies quiescence");
    const request = owned(f);
    assert.equal(f.bridge.diagnostics().idle, false, "a pending or active session must keep fast polling");
    f.step(request, true, true);
    assert.equal(f.bridge.diagnostics().idle, false, "native restoration keeps fast polling");
    f.status({bIsOpen: false}); f.step();
    assert.equal(f.bridge.diagnostics().idle, true, "fully closed restoration returns to idle");
    f.bridge.dispose();
}

{
    const f = fixture(); f.step();
    for (let i = 0; i < 8; ++i) {
        const before = f.inspections();
        f.advance(75);
        assert.equal(f.inspections(), before, "idle watchdog coalesces a recent helper inspection");
        f.step();
        assert(f.inspections() > before, "helper polls still perform full inspection");
    }
    f.bridge.dispose();
}
{
    const f = fixture(); f.step();
    assert(f.nodes.size > 0, "idle readiness can mask native presentation before a summon");
    f.advance(850); // A recent full scan must not postpone the 900 ms lease expiry.
    f.advance(51);
    assert.equal(f.nodes.size, 0, "lease expiry removes idle suppression without a helper poll");
    f.advance(600);
    assert(!f.alive(), "the independent orphan timer still disposes an unstepped idle bridge");
    f.bridge.dispose();
}
{
    const f = fixture(); f.step();
    f.status({bIsOpen: true}, false);
    f.advance(100);
    assert(f.bridge.diagnostics().session, "periodic inspection discovers status when callbacks are absent");
    f.advance(401);
    assert(f.nativeOpen(), "an unacknowledged request still reaches independent native fallback");
    f.bridge.dispose();
}
{
    const f = fixture(); owned(f);
    const before = f.inspections(); f.advance(50);
    assert(f.inspections() > before, "busy sessions keep full watchdog inspections");
    f.bridge.dispose();
}
{
    const f = fixture(); f.step(); f.advance(500); f.step();
    f.advance(-100);
    assert(f.bridge.expired() && f.nodes.size === 0, "an idle clock reversal withdraws suppression immediately");
    f.bridge.dispose();
}
function domOwned(f, automatic = true) {
    f.step();
    if (automatic) f.manager.SetVirtualKeyboardShownInternal(true);
    else f.status({bIsOpen: true});
    const s = f.step();
    assert(s.eligible && !s.local && !f.nativeOpen());
    assert(f.step(s.request).active); return s.request;
}
// Password fields stay with Steam. editingFixture throws on any read of the
// field's value; only the focused element's type is needed for this decision.
for (const notification of [false, true]) for (const callback of [false, true]) {
    const f = fixture(false, true, false, false, true, false, 0, null, notification);
    const e = f.dom.field();
    e.type = "password";
    if (callback) f.manager.m_ActiveElementProps.onTextEntered = value => f.deliveries.push(value);
    f.step();
    f.manager.SetVirtualKeyboardShownInternal(true);
    const s = f.step();
    assert(s.steam && !s.eligible && f.nativeOpen() && !f.calls.includes("native-hide"));
    const shows = f.calls.filter(c => c === "window-show").length;
    f.api.ShowWindow();
    assert.equal(f.calls.filter(c => c === "window-show").length, shows + 1);
    assert.equal(f.nodes.size, 0);
    assert(!f.bridge.send(s.request, "fixture"));
    assert.equal(f.deliveries.length, 0);
    assert.equal(f.dom.text(e), "");
    f.manager.SetVirtualKeyboardShownInternal(false);
    const publicField = f.dom.field();
    const next = domOwned(f);
    assert(f.bridge.send(next, "ordinary") && f.dom.text(publicField) === "ordinary");
    f.bridge.dispose();
}
for (const notification of [false, true]) for (const route of ["same", "new", "new-callback"]) {
    const f = fixture(false, true, false, false, true, false, 0, null, notification);
    const first = f.dom.field();
    const request = domOwned(f);
    const password = route === "same" ? first : f.dom.field();
    password.type = "password";
    if (route === "new-callback") f.manager.m_ActiveElementProps.onTextEntered = value => f.deliveries.push(value);
    const ref = f.manager.m_currentVirtualKeyboardRef;
    // send() can be the first observation after the type or focused field changes.
    assert(!f.bridge.send(request, "stale") && !f.bridge.send(request, "Backspace", true));
    const handedBack = f.step(request);
    assert(handedBack.request !== request && handedBack.steam && !handedBack.eligible &&
        f.nativeOpen() && f.manager.m_currentVirtualKeyboardRef === ref);
    assert.equal(f.nodes.size, 0);
    assert.equal(f.dom.text(password), "");
    assert.equal(f.deliveries.length, 0);
    f.bridge.dispose();
}
{
    const f = fixture(false, true, false, false, true);
    const e = f.dom.field();
    f.manager.m_ActiveElementProps.onTextEntered = value => f.deliveries.push(value);
    const request = domOwned(f);
    assert(f.bridge.send(request, "ordinary"));
    f.manager.m_ActiveElementProps.onEnterKeyPress = () => { e.type = "password"; return "Enter"; };
    assert(!f.bridge.send(request, "Enter", true), "a callback that changes the type cannot forward a key");
    assert(!f.bridge.send(request, "stale") && f.step().steam && f.nativeOpen());
    assert.deepEqual(f.deliveries, ["ordinary"]);
    f.bridge.dispose();
}
{
    const f = fixture(false, true, false, false, true);
    const e = f.dom.field(), request = domOwned(f);
    assert(f.bridge.send(request, "public"));
    e.onKeyDown = event => { if (event.key === "Backspace") e.type = "password"; };
    assert(!f.bridge.send(request, "Backspace", true), "recheck privacy before the default edit");
    assert.equal(f.dom.text(e), "public");
    assert(f.step().steam && f.nativeOpen());
    f.bridge.dispose();
}
for (const changesBack of [false, true]) {
    const f = fixture(false, true, false, false, true);
    const e = f.dom.field();
    f.deferClose(true);
    f.step(); f.manager.SetVirtualKeyboardShownInternal(true);
    const pending = f.step();
    e.type = "password";
    const closing = f.step(pending.request);
    assert(closing.open && closing.steam && !closing.eligible && !f.bridge.send(pending.request, "stale"));
    if (changesBack) e.type = "text"; // Cannot revive the request that observed a password.
    f.flushCloses();
    assert(f.step().steam && f.nativeOpen() && f.dom.doc.activeElement === e,
        "finish the pending close before handing the protected field back");
    f.bridge.dispose();
}
{
    const f = fixture(true, true, false, false, true, false, 3000);
    f.dom.field().type = "password";
    const s = f.step();
    assert(s.steam && !s.eligible && f.nativeOpen() && !f.calls.includes("native-hide"),
        "update adoption leaves a handed-back password keyboard visible");
    f.bridge.dispose();
}
{
    const f = fixture(false, true, false, false, true), e = f.dom.field();
    const request = domOwned(f);
    f.restoreAs(null); // Steam has not yet acknowledged its Show.
    e.type = "password";
    const waiting = f.step(request);
    assert(waiting.open && waiting.steam && !waiting.eligible && !f.nativeOpen() && f.bridge.diagnostics().restoring,
        "Focus mode and dictation holds must yield throughout a pending private hand-back");
    f.status({bIsOpen: true, sOverlayKey: MAIN});
    assert(f.step().steam && f.nativeOpen() && f.dom.doc.activeElement === e);
    f.bridge.dispose();
}
for (const production of [false, true]) for (const field of [false, true]) {
    const f = fixture(false, production, false, false, true), e = field ? f.dom.field() : null;
    const generation = domOwned(f, field);
    assert(f.bridge.send(generation, "VKClose") && f.step(generation).active,
        "literal VKClose remains text rather than dismissing the DOM session");
    if (e) assert.equal(f.dom.text(e), "VKClose");
    const shows = f.calls.filter(c => c === "native-show").length;
    assert(f.bridge.send(generation, "VKClose", true), "DOM Escape acknowledges dismissal");
    const state = f.step(generation);
    assert(!state.open && !state.active && !state.eligible && !f.nativeOpen(),
        "Escape closes field and bare-dashboard sessions without native fallback");
    assert(!f.manager.logicalOpen && !f.manager.m_currentVirtualKeyboardRef && !f.manager.m_ActiveElementProps,
        "Escape clears Steam's logical keyboard state and retained target");
    assert.equal(state.events.at(-1).code, "release-dismissed");
    assert(!f.bridge.send(generation, "late"), "dismissed requests reject queued text");
    assert.equal(f.calls.filter(c => c === "native-show").length, shows, "Escape never reopens native");
    if (e) assert.equal(f.dom.text(e), "VKClose");
    f.bridge.dispose();
}
// With the dashboard closed, Steam replays a game overlay's input focus when
// its keyboard closes and gives gamepad focus to the element under the laser.
// The field we hold keeps it; once released, the replay is Steam's again.
for (const production of [false, true]) {
    const f = fixture(false, production, false, false, true), e = f.dom.field(true, true, "DIV");
    const generation = domOwned(f, true);
    const tree = {Root: {Element: {contains: () => true}}};
    f.focusUnderMouse(tree);
    assert(f.dom.doc.activeElement === e && f.step(generation).active && f.bridge.send(generation, "a"),
        "Steam's replay leaves the held field focused and typing");
    assert.equal(f.dom.text(e), "a");
    assert(f.bridge.send(generation, "VKClose", true) && !f.step(generation).active);
    f.focusUnderMouse(tree);
    assert(f.dom.doc.activeElement === f.dom.doc.body, "released, the replay moves focus as Steam does");
    f.bridge.dispose();
    assert(f.root.vrGamepadInput.FocusItemUnderMouse === f.oldFocus, "disposal removes the hook");
}
// A controller button Steam's overlay navigation gets, such as the trigger
// pressing Full Keyboard's keys in passthrough, finds no navigation item
// focused and the tree takes focus to its first element: not from our field.
for (const production of [false, true]) {
    const f = fixture(false, production, false, false, true), e = f.dom.field(true, true, "DIV");
    const generation = domOwned(f, true);
    const tree = new NavTree(() => true, f.dom.doc), elsewhere = new NavTree(() => false, f.dom.doc);
    assert(tree.TakeFocus() === false && f.dom.doc.activeElement === e && f.step(generation).active &&
        f.bridge.send(generation, "b"), "the tree holding our field leaves its focus");
    assert.equal(f.dom.text(e), "b");
    assert(elsewhere.TakeFocus() === true && f.dom.doc.activeElement === f.dom.doc.body,
        "another tree takes focus as Steam does");
    e.focus();
    f.bridge.dispose();
    assert(tree.TakeFocus() === true && f.dom.doc.activeElement === f.dom.doc.body, "disposal removes the hook");
}
for (const production of [false, true]) {
    const f = fixture(false, production), generation = owned(f);
    assert(f.bridge.send(generation, "VKClose") && f.step(generation).active,
        "literal VKClose remains text on the callback route");
    assert.deepEqual(f.deliveries, ["VKClose"]);
    assert(f.bridge.send(generation, "VKClose", true) && !f.step().open && !f.nativeOpen(),
        "callback Escape retains its existing dismissal behavior");
    f.bridge.dispose();
}
for (const production of [false, true]) {
    const f = fixture(false, production, true, false, true);
    f.selectFrame(1);
    let generation = externalOwned(f);
    f.selectFrame(2, [MAIN]);
    const e = f.dom.field(false);
    let state = f.step(generation);
    assert(state.eligible && !state.local && state.request !== generation);
    generation = state.request;
    assert(f.step(generation).active && f.bridge.send(generation, "search"));
    for (let cycle = 0; cycle < 4; ++cycle) {
        // The hidden Steam document keeps exactly the same active input/ref.
        f.dom.doc.visibilityState = "hidden";
        f.selectFrame(1);
        assert(!f.bridge.send(generation, "wrong owner"));
        state = f.step(generation);
        assert(!state.active && !state.local && state.externalCandidate?.requireActive === true,
            "a remembered local frame needs a fresh independent active-overlay guard");
        const pending = state.externalCandidate;
        assert(!f.bridge.send(pending.request, "before guard"));
        state = f.bridge.prepareExternal(pending.request, pending.key);
        generation = state.request;
        assert(state.local && f.step(generation).active,
            "verified local ownership follows the selected frame without a native summon");
        f.dom.doc.visibilityState = "visible";
        f.selectFrame(2, [MAIN]);
        state = f.step(generation);
        assert(state.eligible && !state.local && !state.externalRestore);
        generation = state.request;
        assert(f.step(generation).active && f.bridge.send(generation, "!"));
    }
    assert.equal(f.dom.text(e), "search!!!!", "only Steam-owned generations can edit search");
    f.bridge.dismiss(generation);
    f.selectFrame(1);
    assert(!f.step().open && !f.step().externalCandidate, "X prevents selection-driven reopening");
    f.bridge.dispose();
}
for (const expire of [false, true]) {
    const f = fixture(false, false, true, false, true);
    f.selectFrame(1); externalOwned(f);
    f.selectFrame(2, [MAIN]); f.dom.field();
    let state = f.step(); f.step(state.request);
    f.dom.doc.visibilityState = "hidden"; f.selectFrame(1);
    state = f.step(); const pending = state.externalCandidate;
    assert(pending?.requireActive);
    if (expire) f.advance(401);
    else f.selectFrame(3); // Unknown/streaming frames must not inherit local input.
    assert(!f.bridge.prepareExternal(pending.request, pending.key).active && !f.step().external,
        "a late guard reply cannot revive an expired or superseded selection");
    f.bridge.dispose();
}
{
    const f = fixture(false, false, true, false, true);
    f.selectFrame(1); externalOwned(f);
    f.selectFrame(2, [MAIN]); const e = f.dom.field();
    let state = f.step(); const request = state.request; f.step(request);
    f.dom.doc.visibilityState = "hidden";
    assert(!f.bridge.send(request, "stale"), "owner visibility loss stops input before tab metadata catches up");
    assert(f.step().open && !f.step().active && !f.step().externalCandidate);
    f.advance(50); f.selectFrame(1);
    state = f.step(); const candidate = state.externalCandidate;
    assert(candidate?.requireActive, "the selected-frame update completes the bounded handoff");
    state = f.bridge.prepareExternal(candidate.request, candidate.key);
    assert(f.step(state.request).active && f.step(state.request).local && f.dom.text(e) === "");
    f.bridge.dispose();
}
for (const dispose of [false, true]) {
    const f = fixture(false, false, false, false, true), e = f.dom.field();
    const generation = domOwned(f);
    f.dom.doc.visibilityState = "hidden";
    if (dispose) f.bridge.dispose();
    else assert(!f.bridge.send(generation, "hidden"));
    assert(!f.nativeOpen() && f.dom.text(e) === "", "a hidden owner is never typed into or restored");
    f.bridge.dispose();
}
for (const production of [false, true]) for (const automatic of [false, true]) {
    const f = fixture(false, production, false, false, true), e = f.dom.field();
    const generation = domOwned(f, automatic);
    assert(f.bridge.send(generation, "a🧪b"));
    assert(f.bridge.send(generation, "ArrowLeft", true));
    assert(f.bridge.send(generation, "Backspace", true));
    assert(f.bridge.send(generation, "é"));
    assert.equal(f.dom.text(e), "aéb", "DOM route edits the retained field including surrogate pairs");
    f.dom.onInput(e, () => {
        f.manager.m_ActiveElementProps = {...f.manager.m_ActiveElementProps};
    });
    assert(f.bridge.send(generation, "ArrowLeft"));
    assert.equal(f.dom.text(e), "aéArrowLeftb", "text spelling a control name remains ordinary text");
    assert.equal(f.step(generation).request, generation, "React prop refresh keeps the same DOM generation");
    assert.equal(f.wrongTarget.length, 0, "Steam input cannot escape to a background app");
    assert.equal(f.deliveries.length, 0, "DOM delivery never uses the global/native text routes");
    const next = f.dom.field(), changed = f.step(generation);
    assert(changed.request !== generation && !changed.active);
    assert(!f.bridge.send(generation, "stale"), "a changed DOM target rejects old queued text");
    assert(f.step(changed.request).active && f.bridge.send(changed.request, "new"));
    assert.equal(f.dom.text(next), "new");
    const shows = f.calls.filter(x => x === "native-show").length;
    f.dom.doc.activeElement = f.dom.doc.body;
    const blurred = f.step(changed.request);
    assert(!blurred.open && !blurred.active && !f.nativeOpen(), "DOM blur dismisses instead of restoring a stale field");
    assert(!f.bridge.send(changed.request, "late") &&
        f.calls.filter(x => x === "native-show").length === shows);
    f.bridge.dispose();
}
{
    const f = fixture(false, false, false, false, true), e = f.dom.field();
    let generation = domOwned(f);
    assert(f.bridge.dismiss(generation));
    assert(!f.manager.m_currentVirtualKeyboardRef && f.manager.m_lastActiveVirtualKeyboardRef);
    generation = domOwned(f, false);
    assert(f.bridge.send(generation, "reopened") && f.dom.text(e) === "reopened",
        "button summon restores only Steam's still-valid last field after X");
    f.manager.m_ActiveElementProps.onEnterKeyPress = () => "VKClose";
    assert(f.bridge.send(generation, "Enter") && f.step(generation).active,
        "literal Enter text does not invoke a Steam action");
    assert(f.bridge.send(generation, "Enter", true) && !f.step(generation).open,
        "real Enter preserves the owning field's action and dismissal");
    f.bridge.dispose();
}
// Steam's friends chat submits on a plain Enter keydown and leaves Shift+Enter
// to the textarea, which inserts a line break.
for (const production of [false, true]) {
    const f = fixture(false, production, false, false, true), chat = f.dom.field(true, true, "TEXTAREA");
    chat.onKeyDown = event => {
        if (event.type === "keydown" && event.key === "Enter" && !event.shiftKey) {
            event.preventDefault(); f.dom.events.push("chat-send");
        }
    };
    let generation = domOwned(f);
    assert(f.step(generation).multiline, "a retained textarea reports multiline");
    assert(f.bridge.send(generation, "one") && f.bridge.send(generation, "ShiftEnter", true) &&
        f.bridge.send(generation, "two"));
    assert.equal(f.dom.text(chat), "one\ntwo", "Shift+Enter inserts one line break");
    assert(f.dom.events.includes("keydown:Shift+Enter") && !f.dom.events.includes("chat-send"),
        "the page sees a shifted Enter and does not submit");
    assert(f.bridge.send(generation, "ShiftEnter") && f.dom.text(chat) === "one\ntwoShiftEnter",
        "text spelling the control name remains ordinary text");
    assert(f.bridge.send(generation, "Enter", true) && f.dom.events.includes("chat-send") &&
        f.dom.text(chat) === "one\ntwoShiftEnter", "a plain Enter still submits");
    const input = f.dom.field(), changed = f.step(generation);
    generation = changed.request;
    assert(f.step(generation).active && !f.step(generation).multiline, "a single-line field is not multiline");
    const events = f.dom.events.length;
    assert(!f.bridge.send(generation, "ShiftEnter", true) && f.dom.text(input) === "" &&
        f.dom.events.length === events, "a single-line field never receives or submits a paragraph break");
    f.bridge.dispose();
}
// Rich-text fields, such as a game's notes in its Steam overlay, are
// contenteditable elements that Steam validates like any field. They type
// like a textarea; Enter adds a paragraph unless the page takes it, and never
// submits a form.
for (const production of [false, true]) {
    const f = fixture(false, production, false, false, true), note = f.dom.field(true, true, "DIV");
    const generation = domOwned(f);
    assert(f.step(generation).multiline, "a rich-text field reports multiline");
    assert(f.bridge.send(generation, "notes") && f.bridge.send(generation, "Backspace", true) &&
        f.bridge.send(generation, "Enter", true) && f.bridge.send(generation, "one") &&
        f.bridge.send(generation, "ShiftEnter", true) && f.bridge.send(generation, "two"));
    assert.equal(f.dom.text(note), "note\none\ntwo", "text, Backspace and both breaks reach the field");
    assert(f.dom.events.includes("insertParagraph") && f.dom.events.includes("insertLineBreak") &&
        !f.dom.events.includes("submit"), "Enter adds a paragraph, Shift+Enter a line break, and neither submits");
    note.onKeyDown = event => { if (event.key === "Enter") event.preventDefault(); };
    const paragraphs = f.dom.events.filter(e => e === "insertParagraph").length;
    assert(f.bridge.send(generation, "Enter", true) &&
        f.dom.events.filter(e => e === "insertParagraph").length === paragraphs,
        "an editor that handles Enter itself gets only the key");
    f.bridge.dispose();
}
{
    // Without Steam's validation, an editable DIV stays native like any field.
    const f = fixture(false, false, false, false, true);
    f.dom.field(false, false, "DIV");
    f.step(); f.manager.SetVirtualKeyboardShownInternal(true);
    const s = f.step();
    assert(!s.eligible && f.nativeOpen(), "an unvalidated rich-text field stays native");
    f.bridge.dispose();
}
{
    const f = fixture();
    const generation = owned(f), calls = f.calls.length;
    assert(!f.step(generation).multiline, "a callback route is never multiline");
    assert(!f.bridge.send(generation, "ShiftEnter", true) && f.calls.length === calls && f.deliveries.length === 0,
        "a callback route never receives a paragraph break");
    f.bridge.dispose();
}
for (const production of [false, true]) {
    const f = fixture(false, production, false, false, true);
    let generation = domOwned(f, false);
    assert(f.step(generation).events.some(e => e.code === "button-summon" && e.request === generation),
        "a dashboard button request is reported as a button summon");
    assert(f.bridge.send(generation, "no recipient") && !f.dom.events.includes("input"),
        "dashboard button opens ours without a field and cannot send text to any app");
    assert(f.bridge.send(generation, "ArrowDown", true));
    const e = f.dom.field(); f.manager.SetVirtualKeyboardShownInternal(true);
    const next = f.step(generation);
    assert(next.request !== generation && next.eligible && !next.active);
    assert(!next.events.some(e => e.code === "button-summon" && e.request === next.request),
        "field focus is not a button summon");
    generation = next.request;
    assert(f.step(generation).active && f.bridge.send(generation, "field"));
    assert.equal(f.dom.text(e), "field", "search focus transfers the bare dashboard session to its own field");
    f.bridge.dispose();
}
{
    // A field whose focus predates bridge installation still emits a click.
    const g = fixture(false, false, false, false, true), input = g.dom.field(false, false);
    const ref = g.manager.m_currentVirtualKeyboardRef;
    g.manager.m_currentVirtualKeyboardRef = {BIsElementValidForInput: () => false};
    input.click();
    assert.equal(g.manager.m_currentVirtualKeyboardRef, ref);
    const request = domOwned(g);
    assert(g.bridge.send(request, "click") && g.dom.text(input) === "click");
    g.bridge.dispose();
}
for (const dispose of [false, true]) {
    const f = fixture(false, false, false, false, true); f.dom.field();
    const request = domOwned(f), shows = f.calls.filter(x => x === "native-show").length;
    f.dom.doc.activeElement = f.dom.doc.body;
    if (dispose) f.bridge.dispose(); else { f.advance(901, false); f.step(request); }
    assert(!f.nativeOpen() && f.calls.filter(x => x === "native-show").length === shows,
        "expiry and shutdown cannot restore a blurred DOM field before Steam clears its ref");
    f.checkOwnership(); f.bridge.dispose();
}
for (const production of [false, true]) {
    const f = fixture(false, production, false, false, true), e = f.dom.field(false);
    assert(!f.manager.m_currentVirtualKeyboardRef.BIsElementValidForInput(),
        "Steam's shared-context document can make its predicate false for an owner-window field");
    const request = domOwned(f);
    assert(f.bridge.send(request, "bound") && f.dom.text(e) === "bound",
        "synchronous owner-document focus binds the exact Steam ref despite the wrong-document predicate");
    const ref = f.manager.m_currentVirtualKeyboardRef;
    f.bridge.dismiss(request);
    const next = domOwned(f, false);
    assert(f.bridge.send(next, " again") && f.dom.text(e) === "bound again");
    // Merely polling another active input or calling SetActiveRef outside its
    // focus event cannot attach a stale field ref to that input.
    const other = f.dom.field(false);
    f.manager.SetVirtualKeyboardActiveRef(ref);
    assert(!f.bridge.send(next, "stale") && f.dom.text(other) === "");
    f.bridge.dispose();
}
{
    const f = fixture(false, false, false, false, true), e = f.dom.field();
    f.manager.m_ActiveElementProps.BIsElementValidForInput = () => false;
    // The actual field ref is authoritative; a stale or foreign ref cannot bind text.
    f.manager.m_currentVirtualKeyboardRef = {BIsElementValidForInput: () => false};
    f.step(); f.manager.SetVirtualKeyboardShownInternal(true);
    assert(f.nativeOpen() && !f.step().eligible && !f.bridge.send(1, "no"));
    assert.equal(f.dom.text(e), ""); f.bridge.dispose();
}
for (const production of [false, true]) {
    const f = fixture(false, production); f.newTarget();
    // Ordinary Steam search has Enter handling but no field-bound text callback.
    // Its global controller route can still target the app behind the dashboard.
    f.manager.m_ActiveElementProps = {onEnterKeyPress() {}};
    f.step(); f.status({bIsOpen: true}); const s = f.step(); f.step(s.request);
    f.bridge.send(s.request, "private fixture");
    assert.equal(f.wrongTarget.length, 0, "Steam fields cannot deliver through the global app-targeted controller route");
    assert(f.nativeOpen() && !f.step().eligible,
        "leave native available when no field-bound text delivery exists");
    f.bridge.dispose();
}
for (const production of [false, true]) {
    const f = fixture(false, production); f.newTarget(); const request = owned(f);
    const target = f.manager.m_currentVirtualKeyboardRef;
    f.manager.m_ActiveElementProps = {onEnterKeyPress() {}};
    assert(!f.bridge.send(request, "late private fixture"),
        "losing the bound callback cancels stale delivery before any global dispatch");
    assert(f.nativeOpen() && !f.step().eligible && f.manager.m_currentVirtualKeyboardRef === target,
        "callback loss restores the same native field without losing its target");
    assert.equal(f.wrongTarget.length, 0);
    assert.equal(f.deliveries.length, 0);
    f.bridge.dispose();
}
for (const deferred of [false, true]) {
    const f = fixture(); f.newTarget();
    f.deferHide(deferred);
    f.step(); f.status({bIsOpen: true});
    const s = f.step();
    if (!deferred) assert(f.step(s.request).active);
    f.status({bIsOpen: true, sOverlayKey: "unknown.overlay"});
    assert(!f.manager.logicalOpen && !f.manager.m_currentVirtualKeyboardRef,
        "a competing provider clears the former owner's retained Steam state");
    assert(f.nativeOpen() && !f.step().eligible);
    f.bridge.dispose();
    assert(!f.manager.logicalOpen && f.nativeOpen(), "dispose preserves only the newer native owner");
}
for (const external of [false, true]) for (const shutdown of [false, true]) {
    const f = fixture(false, false, external); f.newTarget();
    if (external) externalOwned(f); else owned(f);
    if (!shutdown) f.advance(901, false);
    // Native metadata can change before its status notification is delivered.
    f.status({bIsOpen: true, sOverlayKey: "unknown.overlay"}, !shutdown);
    if (shutdown) f.bridge.dispose();
    const s = f.bridge.diagnostics();
    assert(!s.eligible && !s.externalRestore && !f.manager.logicalOpen,
        "expiry or shutdown abandons the old owner when a newer native request already exists");
    assert(f.nativeOpen() && !f.calls.includes("native-show"),
        "fallback cannot restore the old Steam provider over a newer native request");
    f.checkOwnership(); f.bridge.dispose();
}
for (const external of [false, true]) {
    const f = fixture(false, true, external); f.newTarget();
    if (external) externalOwned(f); else owned(f);
    f.breakStatus();
    assert(f.step().unavailable && !f.manager.logicalOpen,
        "incompatible native status cannot prevent retained Steam ownership cleanup");
    if (!external) assert(!f.manager.m_currentVirtualKeyboardRef);
    assert(!f.calls.includes("native-show") && !f.alive() && !f.observing());
    assert.equal(f.calls.filter(c => c === "native-hide").length, 1,
        "unknown presentation cannot authorize another native Hide during cleanup");
}
{
    const f = fixture(); f.newTarget(); const target = f.manager.m_currentVirtualKeyboardRef;
    owned(f);
    f.status({bIsOpen: true, bMinimal: false, bDispatchEventsToSteamVR: true});
    assert(!f.step().eligible && f.nativeOpen() && f.manager.logicalOpen &&
        f.manager.m_currentVirtualKeyboardRef === target,
        "an unsupported native mode for the same owner retains its native field and flag");
    f.bridge.dispose(); f.checkOwnership();
}
for (const dispose of [false, true]) for (const key of [null, "unknown.overlay", MAIN]) {
    const f = fixture(); f.newTarget(); const target = f.manager.m_currentVirtualKeyboardRef;
    const request = owned(f);
    f.restoreAs(key);
    if (dispose) f.bridge.dispose();
    else f.step(request, true, true);
    f.advance(401);
    assert.equal(f.manager.logicalOpen, key === MAIN, "restore retains Steam state only for the exact native owner");
    assert.equal(!!f.manager.m_currentVirtualKeyboardRef, key === MAIN);
    if (key === MAIN) assert.equal(f.manager.m_currentVirtualKeyboardRef, target);
    assert.equal(f.nativeOpen(), key !== null, "failed restore cannot close another native provider");
    f.checkOwnership();
    f.bridge.dispose();
}
{
    const f = fixture(); f.newTarget(); owned(f); f.restoreAs(null);
    f.bridge.dispose();
    assert(f.observing(), "shutdown observes a pending restore for its bounded verification window");
    f.status({bIsOpen: true, sOverlayKey: MAIN});
    const nextTarget = {};
    f.manager.m_currentVirtualKeyboardRef = nextTarget;
    f.advance(401);
    assert(!f.observing() && f.manager.logicalOpen && f.manager.m_currentVirtualKeyboardRef === nextTarget,
        "a later same-owner native summon cancels old cleanup and releases the temporary observer");
}
{
    const f = fixture(); f.newTarget(); const request = owned(f);
    f.deferHide(true); f.status({bIsOpen: true});
    assert(f.nativeOpen() && f.manager.logicalOpen && !f.step(request).eligible,
        "a failed dismissal retains state for the native keyboard that is still open");
    f.checkOwnership(); f.bridge.dispose();
}
for (const deferred of [false, true]) {
    const f = fixture(); f.newTarget(); f.deferClose(deferred);
    f.step(); f.status({bIsOpen: true});
    if (deferred) {
        assert(!f.step().eligible, "wait for our delayed physical close reaction");
        f.flushCloses();
    }
    const s = f.step();
    assert(f.step(s.request).active && f.manager.logicalOpen && f.manager.m_currentVirtualKeyboardRef,
        "our single close acknowledgement preserves the Steam field in either callback order");
    f.manager.SetVRKeyboardOpenForThisInstance(false);
    assert(!f.manager.logicalOpen && !f.manager.m_currentVirtualKeyboardRef && !f.step().eligible,
        "a subsequent Steam close passes through and ends replacement without native restore");
    assert(!f.nativeOpen() && !f.calls.includes("native-show"));
    assert(!f.bridge.diagnostics().expectedClose, "the close marker cannot outlive its request");
    assert.deepEqual(Array.from(f.bridge.diagnostics().events, e => e.code),
        ["status-store", "begin", "button-summon", "acknowledged", "steam-closed"],
        "events retain transitions that happen between polls");
    f.bridge.dispose();
}
{
    const f = fixture(false, false, true), request = externalOwned(f);
    // App, helper and native guard are all gone: no further step/restore ack.
    f.advance(901);
    assert(f.bridge.expired() && f.nodes.size === 0 && !f.bridge.diagnostics().active);
    assert(f.bridge.diagnostics().externalRestore && !f.nativeOpen(),
        "no external provider can restore a prior request after its guard is gone");
    f.status({bIsOpen: true, sOverlayKey: "gamescope.gamescope-0.window.62"});
    f.api.ShowWindow();
    assert(f.nativeOpen() && f.calls.includes("window-show") && !f.bridge.send(request, "stale"),
        "a fresh native summon stays visible after all replacement processes exit");
    f.advance(601);
    assert(!f.alive() && !f.observing() && f.keyboard.Hide === f.oldHide,
        "the expired hook removes itself without a surviving helper");
}
// Steam opens windows after installation too, such as a game's overlay when
// the game starts, and closes them when it ends. The bridge adopts each one
// and drops it once closed, so a window reopened under the same key has
// exactly one owner again.
for (const provider of ["shared", "own"]) {
    const f = fixture(false, false, false, false, false, false, 0, provider);
    const key = "valve.steam.gamepadui.appoverlay.1.1";
    f.step(); f.status({bIsOpen: true, sOverlayKey: key});
    let s = f.step();
    assert(!s.eligible && f.nativeOpen(), "a window the bridge has not seen stays native");
    f.status({bIsOpen: false}); f.step();
    const first = f.addWindow();
    f.step(); f.status({bIsOpen: true, sOverlayKey: key});
    s = f.step();
    assert(s.eligible && f.step(s.request).active && !f.nativeOpen(), "a window opened later is adopted");
    assert(f.bridge.send(s.request, "late window fixture") && f.deliveries.at(-1) === "late window fixture",
        "its field receives the text");
    f.closeWindow();
    s = f.step();
    assert(!s.active && !f.nativeOpen() && !first.manager.logicalOpen,
        "closing the window ends its session without reopening Steam's keyboard");
    assert(first.manager.SetVRKeyboardOpenForThisInstance === first.originals.open &&
        first.manager.HandleVirtualKeyDown === first.originals.key, "a closed window's hooks are removed");
    if (provider === "own")
        assert(first.provider.Show === first.originals.show && first.provider.Hide === first.originals.hide,
            "and its own provider's");
    else assert(f.keyboard.Hide !== f.oldHide, "a provider the main window shares stays hooked");
    const again = f.addWindow();
    f.step(); f.status({bIsOpen: true, sOverlayKey: key});
    s = f.step();
    assert(s.eligible && f.step(s.request).active && !f.nativeOpen(),
        "a window reopened under the same key has one owner again");
    assert(f.bridge.dismiss(s.request) && !f.step().open);
    f.status({sOverlayKey: MAIN});
    assert(owned(f), "the main window still summons");
    f.bridge.dispose();
    // A shared provider was already hooked when the window opened; the main
    // window's original stands for it.
    assert(again.manager.SetVRKeyboardOpenForThisInstance === again.originals.open &&
        (provider === "shared" || again.provider.Hide === again.originals.hide) && f.keyboard.Hide === f.oldHide,
        "disposal removes adopted windows' hooks too");
}
// The bridge reports Steam's keyboard serving a request it left native, such
// as a web page's field, so a panel held without a field can give way.
{
    const f = fixture(false, false, false, false, true);
    const web = {bIsOpen: true, sOverlayKey: "valve.steam.browserview_MainBrowser_2", bDispatchEventsToSteamVR: true};
    f.step(); f.status(web);
    assert(f.step().steam, "Steam's keyboard serving a web page is reported");
    f.status({bIsOpen: false, sOverlayKey: MAIN, bDispatchEventsToSteamVR: false});
    assert(!f.step().steam, "and no longer once it closes");
    const generation = domOwned(f, false);
    assert(!f.step(generation).steam, "a session of ours is not Steam's");
    f.status(web);
    const s = f.step(generation);
    assert(!s.active && s.steam, "a web page taking Steam's keyboard from our session is reported");
    f.bridge.dispose();
}
// A window opened later that cannot be hooked stays native, without its
// partial hooks, and the other windows keep their replacement.
{
    const f = fixture(false, false, false, false, false, false, 0, "own");
    const w = f.addWindow();
    Object.defineProperty(w.manager, "HandleVirtualKeyDown",
        {value: w.originals.key, writable: false, configurable: false});
    f.step(); f.status({bIsOpen: true, sOverlayKey: "valve.steam.gamepadui.appoverlay.1.1"});
    const s = f.step();
    assert(f.alive() && !s.eligible && f.nativeOpen(), "an unhookable late window stays native");
    assert(w.manager.SetVRKeyboardOpenForThisInstance === w.originals.open && w.provider.Hide === w.originals.hide,
        "without the hooks applied before the failure");
    f.status({bIsOpen: false, sOverlayKey: MAIN}); f.step();
    assert(owned(f), "the main window keeps its replacement");
    f.bridge.dispose();
}
for (const production of [false, true]) {
    const f = fixture(false, production, false, true);
    f.step(); f.status({bIsOpen: true, sOverlayKey: "valve.steam.gamepadui.barpopup"});
    const s = f.step();
    assert(s.eligible && f.step(s.request).active && !f.nativeOpen(),
        "a second owner sharing the provider can acquire its native session");
    assert.equal(f.calls.filter(c => c === "native-hide").length, 1,
        "takeover calls the original provider rather than another owner's hook");
    assert(f.bridge.send(s.request, "shared provider fixture"));
    assert(f.bridge.dismiss(s.request) && !f.step().open && !f.nativeOpen());
    assert.equal(f.calls.filter(c => c === "native-hide").length, 2, "dismiss invokes the provider once");
    f.status({sOverlayKey: MAIN});
    assert(owned(f), "the first owner can still summon after the shared owner's dismissal");
    f.bridge.dispose();
    assert.equal(f.keyboard.Hide, f.oldHide, "restore the single shared provider hook");
}
{
    const f = fixture(false, false, true), generation = externalOwned(f);
    assert.equal(f.bridge.send(generation, "private fixture"), false, "external text stays in the local input backend");
    for(let i=0;i<8;++i) { f.status({bIsOpen:false}); assert.equal(f.step(generation).request,generation); }
    assert(f.bridge.dismiss(generation));
    assert(!f.step().open && !f.step().externalRestore, "X cancels native recovery without reopening");
    const next = externalOwned(f); assert.notEqual(next, generation);
    f.step(next, true, true);
    const s=f.step();
    assert(s.externalRestore && !s.active && !s.external, "escape asks the guard to restore its exact target");
    assert(!f.calls.includes("native-show"), "never restore an external target through Steam's own window");
    f.bridge.dispose();
}
{
    const f=fixture(false, false, true), generation=externalOwned(f);
    f.advance(901); const s=f.bridge.diagnostics();
    assert(!s.active && s.externalRestore && f.nodes.size===0, "UI lease withdraws external suppression before guard recovery");
    f.bridge.dispose();
}
{
    // Steam closes its keyboard a moment after Hide. It stays transparent until
    // then, or real keys reach its texture and the next Show flashes them.
    const closing = () => {
        const f = fixture(); owned(f);
        f.deferHide(true);
        f.status({bIsOpen: true});
        assert(f.nativeOpen(), "Steam has not closed yet");
        assert.equal(f.step().events.at(-1).code, "button-toggle");
        assert.equal(f.nodes.size, 1, "a dismissal keeps Steam's keyboard transparent while it closes");
        return f;
    };
    let f = closing();
    f.deferHide(false);
    f.advance(100);
    assert.equal(f.nodes.size, 1, "and through repeated inspections");
    f.status({bIsOpen: false});
    assert.equal(f.nodes.size, 1, "the closed keyboard stays armed for the next summon");
    f.bridge.dispose();
    assert.equal(f.nodes.size, 0, "disposal removes it");

    f = closing();
    f.advance(399);
    assert.equal(f.nodes.size, 1, "the wait is bounded");
    f.step(); f.advance(2);
    assert.equal(f.nodes.size, 0, "a keyboard Steam kept open becomes visible after 400 ms");
    f.bridge.dispose();

    f = closing();
    f.advance(901);
    assert(f.bridge.expired() && f.nodes.size === 0, "lease expiry always shows the stock keyboard");
    f.bridge.dispose();

    f = closing();
    f.status({bIsOpen: true, sOverlayKey: "valve.steam.gamepadui.barpopup"});
    assert.equal(f.nodes.size, 0, "another owner's keyboard is never kept transparent");
    f.bridge.dispose();
}
for (const staleField of [false, true]) {
    const f = fixture(false, false, true);
    if (staleField) f.newTarget();
    const generation = externalOwned(f);
    // The app closes, leaving ours visible. The dashboard's keyboard button
    // now opens for Steam instead of the former Gamescope window.
    f.status({bIsOpen: true, sOverlayKey: MAIN, bDispatchEventsToSteamVR: true});
    const s = f.step(generation);
    assert(!s.open && !s.eligible && !f.nativeOpen(),
        "dashboard button after closing an app must dismiss both presentations");
    assert.equal(s.events.at(-1).code, "button-toggle");
    assert(!s.external && !s.externalRestore, "cancel the former app guard rather than restore native");
    assert(!f.calls.includes("native-show"));
    f.status({bIsOpen: true, sOverlayKey: MAIN});
    const next = f.step();
    assert(f.nativeOpen() && !next.eligible && !f.step(next.request).active,
        "a later dashboard summon without a field callback stays native");
    f.bridge.dispose();
}
{
    const f = fixture(false, false, true), previous = externalOwned(f);
    f.newTarget();
    f.manager.SetVirtualKeyboardShownInternal(true);
    const s = f.step();
    assert(s.eligible && !s.local && s.request !== previous && !f.nativeOpen(),
        "automatic Steam field focus transfers an app session instead of toggling off");
    assert(f.step(s.request).active && f.bridge.send(s.request, "field fixture"));
    f.manager.SetVirtualKeyboardShownInternal(true);
    const again = f.step();
    assert(again.eligible && f.step(again.request).active,
        "explicitly refocusing the same field must keep replacement open");
    f.bridge.dispose();
}
{
    const f = fixture(false, false, true), generation = owned(f);
    f.status({bIsOpen:true,sOverlayKey:"gamescope.gamescope-0.window.72"});
    const s=f.step(generation);
    assert(!s.open && !f.nativeOpen() && !s.externalRestore,
        "the local-app button can dismiss a panel opened in Steam too");
    f.bridge.dispose();
}
{
    const f=fixture(false,false,true), generation=externalOwned(f);
    f.status({bIsOpen:true,sOverlayKey:"unknown.overlay"});
    assert(f.nativeOpen() && !f.step(generation).eligible,
        "unsupported providers still stay native rather than becoming global toggles");
    f.bridge.dispose();
}
{
    const f=fixture(false, false, true); f.step();
    f.status({bIsOpen:true,sOverlayKey:"gamescope.gamescope-0.window.62"});
    const stale=f.step(); f.status({sOverlayKey:"unknown.overlay"});
    assert(!f.bridge.prepareExternal(stale.request,stale.externalCandidate.key).eligible);
    assert(f.nativeOpen() && !f.calls.includes("native-hide"), "stale guard preparation must not close another target");
    f.bridge.dispose();
}
for(const values of [{bDispatchEventsToSteamVR:true},{bMinimal:false},{sOverlayKey:"gamescope.other"}]) {
    const f=fixture(false,false,true); f.step();
    f.status({bIsOpen:true,sOverlayKey:"gamescope.gamescope-0.window.62",...values});
    const s=f.step(); assert(!s.eligible && !s.externalCandidate && f.nativeOpen());
    f.bridge.dispose();
}
for (const production of [false, true]) {
    for (const reason of ["unsupported", "missing route", "unprepared external", "not ready"]) {
        const f = fixture(false, production, true);
        if (reason === "missing route") f.manager.m_fnVROnTextEnteredOverride = null;
        f.step(); f.api.ShowWindow();
        assert(!f.calls.includes("window-show"), "pre-status show is initially gated");
        f.status({bIsOpen: true, sOverlayKey: reason === "unsupported" ? "unknown.overlay" :
            reason === "unprepared external" ? "gamescope.gamescope-0.window.62" : MAIN});
        if (reason === "not ready") f.step(0, false);
        for (let i = 0; i < 8; ++i) { f.advance(100); f.step(0, reason !== "not ready"); }
        assert(f.nativeOpen() && !f.step(0, reason !== "not ready").eligible);
        assert.equal(f.nodes.size, 0, "fallback removes suppression");
        assert.equal(f.calls.filter(c => c === "window-show").length, 1,
            `${reason} replays the gated show exactly once`);
        f.bridge.dispose();
    }
}
{
    const f = fixture(); f.newTarget(); const previous = owned(f);
    f.manager.m_currentVirtualKeyboardRef = null;
    f.manager.m_ActiveElementProps = null;
    f.advance(901, false);
    f.status({bIsOpen: true, sOverlayKey: "unknown.overlay"});
    assert(f.nativeOpen() && !f.step(previous).eligible,
        "expired missing-field fallback preserves a newer unrelated native request");
    assert(!f.calls.includes("native-show"));
    f.bridge.dispose();
}
{
    const f = fixture(); const generation = owned(f);
    f.api.ShowWindow();
    assert(f.bridge.dismiss(generation));
    assert(!f.calls.includes("window-show"), "explicit dismissal discards a gated show");
    f.bridge.dispose();
}
for (const production of [false, true]) {
    const f = fixture(false, production); f.step();
    assert.equal(f.nodes.size, 1, "prearm transparent texture without reading initial text");
    f.api.ShowWindow(); assert.equal(f.calls.length, 0, "gate a pre-show call");
    f.status({bIsOpen: true}); const s = f.step();
    assert(!f.nativeOpen() && s.open && s.eligible && !s.active);
    assert.equal(f.bridge.send(s.request, "early"), false);
    f.manager.HandleVirtualKeyDown("stock-controller");
    assert.deepEqual(f.calls, ["native-hide"], "stock events stay blocked during readiness");
    assert(f.step(s.request).active);
    assert(f.bridge.send(s.request, "café 世界"));
    for (let i = 0; i < 10; ++i) {
        f.status({bIsOpen: false}); // Duplicate native callbacks must not create requests.
        assert.equal(f.step(s.request).request, s.request);
        assert(f.bridge.send(s.request, "a"));
    }
    assert.equal(f.calls.filter(c => c === "native-hide").length, 1);
    assert(!f.calls.includes("window-hide"), "never use the focus-reopening browser hide path");
    assert(!f.calls.includes("native-show"), "clicking/typing cannot reopen the native session");
    f.bridge.dispose();
    assert(f.nativeOpen(), "dispose independently restores native presentation");
    assert.equal(f.manager.HandleVirtualKeyDown, f.oldKey);
    assert.equal(f.manager.SetVRKeyboardOpenForThisInstance, f.oldOpen);
    assert.equal(f.keyboard.Hide, f.oldHide);
    assert.equal(f.api.ShowWindow, f.oldShow);
    assert(!f.alive() && !f.observing(), "remove watchdog and status callback");
}
{
    const f = fixture(false, true); f.status({bDispatchEventsToSteamVR: true});
    const generation = owned(f);
    assert(f.bridge.send(generation, "a") && f.bridge.send(generation, "Backspace", true));
    assert.deepEqual(f.deliveries, ["a", "Backspace"],
        "native-button requests with a field callback retain target-bound text delivery");
    f.bridge.dispose();
}
{
    const f = fixture(); f.newTarget(); const field = [];
    f.manager.m_ActiveElementProps.onTextEntered = value => field.push(value);
    const original = f.manager.m_fnVROnTextEnteredOverride;
    f.status({bDispatchEventsToSteamVR: true}); const generation = owned(f);
    assert(f.bridge.send(generation, "café 世界") && f.bridge.send(generation, "ArrowLeft", true));
    assert.deepEqual(field, ["café 世界", "ArrowLeft"], "retained Steam field receives direct logical keys");
    assert.equal(f.deliveries.length, 0, "field dispatch cannot leak to another focused input route");
    assert.equal(f.manager.m_fnVROnTextEnteredOverride, original, "restore renderer override after each dispatch");
    const refreshed = [];
    f.manager.m_ActiveElementProps = {onTextEntered: value => refreshed.push(value)};
    assert.equal(f.step(generation).request, generation, "field rerenders do not invalidate an acknowledged request");
    assert(f.bridge.send(generation, "b"));
    assert.deepEqual(refreshed, ["b"], "a stable field uses its refreshed callback");
    f.manager.m_ActiveElementProps.onTextEntered = () => { throw Error("fixture field rejected text"); };
    assert.throws(() => f.bridge.send(generation, "unsent"));
    assert.equal(f.manager.m_fnVROnTextEnteredOverride, original, "dispatch errors also restore the renderer override");
    f.bridge.dispose();
}
for (const production of [false, true]) {
    const f = fixture(false, production); f.newTarget(); const previous = owned(f);
    f.manager.m_currentVirtualKeyboardRef = null;
    f.manager.m_ActiveElementProps = null;
    const dashboard = f.step(previous);
    assert(dashboard.request !== previous && !dashboard.open && !dashboard.eligible && !dashboard.local,
        "a cleared Steam field ends its session instead of guessing compositor focus");
    assert(!dashboard.active && !f.bridge.send(previous, "stale"),
        "field loss invalidates old delivery and requires a fresh acknowledgement");
    assert(!f.step(dashboard.request).active && !f.step(dashboard.request).local,
        "a fresh acknowledgement cannot revive input without a new native request");
    assert(!f.manager.logicalOpen, "field loss clears Steam's retained keyboard-open state");
    assert(!f.bridge.send(dashboard.request, "dashboard"),
        "dashboard input cannot use the former Steam field or controller callback");
    assert.equal(f.deliveries.length, 0);
    const stock = [];
    f.manager.m_fnVROnTextEnteredOverride = value => stock.push(value);
    f.manager.HandleVirtualKeyDown("ArrowDown");
    assert.deepEqual(stock, ["ArrowDown"], "dashboard navigation is no longer suppressed as field input");
    f.manager.m_currentVirtualKeyboardRef = undefined;
    f.manager.m_ActiveElementProps = undefined;
    assert.equal(f.step(dashboard.request).request, dashboard.request,
        "missing field metadata cannot repeatedly change the dashboard generation");
    f.newTarget(); f.manager.SetVirtualKeyboardShownInternal(true);
    const next = f.step();
    assert(next.request !== dashboard.request && next.eligible && !next.local && !next.active,
        "a new field focus restores Steam routing with fresh acknowledgement");
    assert(f.step(next.request).active && f.bridge.send(next.request, "new field"));
    f.bridge.dispose();
}
for (const production of [false, true]) {
    for (const beforePoll of [false, true]) {
        const f = fixture(false, production); f.newTarget(); const previous = owned(f);
        f.manager.m_currentVirtualKeyboardRef = null;
        f.manager.m_ActiveElementProps = null;
        if (!beforePoll) {
            const dashboard = f.step(previous);
            assert(!f.step(dashboard.request).active && !dashboard.local && !dashboard.open);
        }
        // A UI hitch can expire the lease before inspect observes the lost
        // field. The fallback must not restore an empty, modal native session.
        f.advance(901);
        assert(!f.nativeOpen() && !f.manager.logicalOpen && !f.bridge.diagnostics().eligible,
            "expired field ownership closes instead of restoring a missing target");
        assert(!f.calls.includes("native-show") && !f.calls.includes("window-show"));
        f.bridge.dispose();
    }
}
{
    const f = fixture(); f.newTarget(); const target = f.manager.m_currentVirtualKeyboardRef;
    const generation = owned(f);
    assert.equal(f.manager.m_currentVirtualKeyboardRef, target, "physical close preserves Steam field target");
    assert(f.manager.logicalOpen);
    assert(f.bridge.dismiss(generation));
    assert(!f.step(generation).open && !f.nativeOpen() && !f.manager.logicalOpen);
    assert.equal(f.manager.m_currentVirtualKeyboardRef, null, "explicit X runs target cleanup");
    for (let i = 0; i < 15; ++i) { f.status({bIsOpen: false}); assert(!f.step(generation).open); }
    assert(!f.calls.includes("native-show"), "X cannot start a show/hide loop");
    f.newTarget(); // A newly focused supported field can acquire another request.
    f.status({bIsOpen: true}); let s = f.step();
    assert(s.request !== generation && f.step(s.request).active);
    assert(!f.bridge.dismiss(generation), "stale dismissal cannot close a later request");
    f.bridge.dispose();
}
{
    const f = fixture(); const generation = owned(f);
    f.status({bIsOpen: true}); // Same-target native keyboard button toggles ours off.
    const toggled = f.step(generation);
    assert(!toggled.open && !f.nativeOpen());
    assert.equal(toggled.events.at(-1).code, "button-toggle", "Keep open sees the button press");
    f.status({bIsOpen: true}); const s = f.step();
    assert(s.request !== generation && !f.step(s.request).active && f.nativeOpen(),
        "a button press without a new field callback leaves the keyboard native");
    f.bridge.dispose();
}
{
    const f = fixture(); let generation = owned(f);
    f.newTarget(); const s = f.step(generation);
    assert(s.request !== generation && !s.active, "same-overlay field change needs fresh readiness");
    assert(!f.bridge.send(generation, "stale"));
    assert(f.step(generation, true, true).eligible, "old escape cannot affect new target");
    generation = s.request; assert(f.step(generation).active);
    f.manager.m_ActiveElementProps.onEnterKeyPress = () => "VKClose";
    assert(f.bridge.send(generation, "Enter", true));
    assert(!f.step(generation).open && !f.nativeOpen(), "Steam field Enter can close the retained session");
    f.bridge.dispose();
}
{
    const f = fixture(); f.newTarget(); const target = f.manager.m_currentVirtualKeyboardRef;
    const generation = owned(f);
    f.step(generation, true, true);
    assert(f.nativeOpen() && !f.step(generation).eligible);
    assert.equal(f.manager.m_currentVirtualKeyboardRef, target, "escape preserves exact field target");
    assert.equal(f.nodes.size, 0);
    assert(!f.step(generation).active, "escape cannot retake its restored native session");
    f.bridge.dispose();
}
{
    const f = fixture(); f.step(); f.status({bIsOpen: true}); const s = f.step();
    f.advance(401);
    assert(f.nativeOpen() && !f.step(s.request).active, "late readiness restores native once");
    assert.equal(f.calls.filter(c => c === "native-show").length, 1);
    f.bridge.dispose();
}
{
    const f = fixture(); const generation = owned(f);
    f.advance(901);
    assert(f.nativeOpen() && !f.step(generation).active, "independent lease restores usable native");
    assert.equal(f.nodes.size, 0);
    assert(!f.bridge.send(generation, "late"));
    f.bridge.dispose();
}
{
    const f = fixture(); const generation = owned(f);
    for (let i = 0; i < 5; ++i) { f.advance(200); f.step(generation, true, false, false); }
    assert(f.nativeOpen() && !f.step(generation).active, "helper traffic cannot renew render-loop health");
    f.bridge.dispose();
}
for (const values of [
    {sOverlayKey: "gamescope.gamescope-0.window.72"},
    {sOverlayKey: "unknown.overlay"},
    {bDispatchEventsToSteamVR: true, bMinimal: false},
    {sOverlayKey: "valve.steam.gamepadui.barpopup"},
]) {
    const f = fixture(); f.step(); f.status({bIsOpen: true, ...values});
    assert(f.nativeOpen() && !f.step().eligible, "unrestorable/external targets remain native");
    assert(!f.calls.includes("native-hide"));
    assert.equal(f.nodes.size, 0);
    f.bridge.dispose();
}
// After an in-app update, the outgoing version's cleanup can leave Steam's
// keyboard open for its request. The incoming bridge adopts that session once
// the app's frames become ready; until then it sends not-ready frames.
{
    const f = fixture(true, false, false, false, false, false, 3000);
    f.manager.m_fnVROnTextEnteredOverride = null;
    const s = f.step();
    assert(!f.nativeOpen() && !s.eligible && !s.active,
        "an update closes an unadoptable handed-back keyboard without acquiring its typing target");
    assert(s.events.some(e => e.code === "update-native-close"));
    assert(!f.bridge.send(s.request, "never delivered"));
    assert.equal(f.wrongTarget.length, 0);
    f.bridge.dispose();
}
{
    const f = fixture(true, false, false, false, false, false, 3000);
    f.manager.m_fnVROnTextEnteredOverride = null;
    f.step(0, false);
    assert(f.nativeOpen(), "a not-ready successor leaves its native fallback available");
    notReadyFor(f, 1000);
    f.status({bIsOpen: true, sOverlayKey: "unknown.new-owner"});
    f.step();
    assert(f.nativeOpen() && !f.calls.includes("native-hide"),
        "an unrelated later native request is not the recorded update handoff");
    f.bridge.dispose();
}
{
    const f = fixture(true, false, false, false, false, false, 3000);
    f.manager.m_fnVROnTextEnteredOverride = null;
    f.step(0, false);
    f.manager.SetVirtualKeyboardShownInternal(true);
    f.step();
    assert(f.nativeOpen() && !f.calls.includes("native-hide"),
        "an explicit same-owner Show supersedes the update handoff");
    f.bridge.dispose();
}
{
    const f = fixture(false, false, false, false, false, false, 3000);
    f.manager.m_fnVROnTextEnteredOverride = null;
    f.step(0, false);
    f.keyboard.Show();
    const s = f.step();
    assert(!f.nativeOpen() && !s.eligible,
        "the first delayed provider Show is still the update handoff, not a later request");
    f.bridge.dispose();
}
for (const guarded of [true, false]) {
    const f = fixture(false, false, true, false, false, false, 3000);
    f.status({bIsOpen: true, sOverlayKey: "gamescope.gamescope-0.window.62"});
    let s = f.step();
    assert(f.nativeOpen() && s.externalCandidate,
        "an update preserves the local-app candidate while the recovery guard prepares");
    s = f.bridge.prepareExternal(s.request, s.externalCandidate.key, guarded);
    s = f.step();
    assert(!f.nativeOpen() && s.eligible === guarded,
        "a guarded handoff keeps its route; a refused guard closes presentation without a route");
    if (guarded) assert(f.step(s.request).active && s.local);
    else assert(!f.bridge.send(s.request, "refused"));
    f.bridge.dispose();
}
function notReadyFor(f, ms) {
    for (let waited = 0; waited < ms; waited += 250) { f.advance(250); f.step(0, false); }
}
{
    const f = fixture(true, false, false, false, false, false, 3000);
    notReadyFor(f, 1500);
    assert(f.nativeOpen() && !f.step(0, false).eligible, "no takeover before the incoming app is ready");
    const s = f.step();
    assert(s.open && s.eligible && !f.nativeOpen(), "the first ready frame adopts the handoff session");
    assert(f.step(s.request).active);
    f.bridge.dispose();
}
{
    const f = fixture(false, false, false, false, false, false, 3000);
    f.status({bIsOpen: true}); notReadyFor(f, 1000);
    const s = f.step();
    assert(s.eligible && !f.nativeOpen(), "a handoff open after install but before the app is ready is adopted");
    assert(f.step(s.request).active);
    f.bridge.dispose();
}
{
    // The handed-back session came from the keyboard button, but adopting it is
    // no new press: a successor held open by Keep open must not close on it.
    const f = fixture(false, false, false, false, true, false, 3000);
    f.step(0, false); f.status({bIsOpen: true}); notReadyFor(f, 1000);
    const s = f.step(), next = f.step(s.request);
    assert(s.eligible && next.active, "the handed-back button session is adopted");
    assert(![...s.events, ...next.events].some(e => e.code === "button-summon"),
        "and not reported as a button summon");
    f.bridge.dispose();
}
{
    // A missing callback cannot hold Steam's keyboard over the update's panel.
    // It is dismissed without acquiring a field; a later field request still works.
    const f = fixture(false, false, false, false, false, false, 3000);
    f.manager.m_fnVROnTextEnteredOverride = null;
    for (let at = 0; at < 2750; at += 250) { f.step(); f.advance(250); } // now 2750 ms
    f.status({bIsOpen: true});
    assert(!f.step().eligible, "nothing to take over while the callback is missing");
    f.advance(150); f.step(); f.advance(150);
    f.manager.m_fnVROnTextEnteredOverride = () => {};
    const s = f.step(), next = f.step(s.request);
    assert(!s.eligible && !next.active && !f.nativeOpen(),
        "a late callback does not retroactively authorize the dismissed update target");
    assert(![...s.events, ...next.events].some(e => e.code === "button-summon"),
        "and still not reported as a button summon");
    f.bridge.dispose();
}
{
    const f = fixture(true, false, false, false, false, false, 3000);
    notReadyFor(f, 3250);
    assert(!f.step().eligible && !f.nativeOpen(),
        "late readiness still closes the recorded update handoff without a typing target");
    f.status({bIsOpen: false}); f.newTarget(); f.status({bIsOpen: true}); const s = f.step();
    assert(f.step(s.request).active, "later native requests are taken over as usual");
    f.bridge.dispose();
}
{
    const f = fixture(true);
    assert(!f.step().eligible && f.nativeOpen(), "leave an already-open native session alone");
    f.status({bIsOpen: false}); f.newTarget(); f.status({bIsOpen: true}); const s = f.step();
    assert(f.step(s.request).active);
    f.bridge.dispose();
}
{
    const f = fixture(); f.manager.m_fnVROnTextEnteredOverride = null;
    f.step(); f.status({bIsOpen: true}); assert(!f.step().eligible);
    f.advance(60); f.manager.m_fnVROnTextEnteredOverride = () => {}; f.advance(50);
    const s = f.step(); assert(s.eligible && f.step(s.request).active, "wait briefly for renderer callback");
    f.bridge.dispose();
}
{
    const f = fixture(); f.deferHide(true); f.step(); f.status({bIsOpen: true}); const s = f.step();
    assert(f.nativeOpen() && !s.eligible && !f.step(s.request).active,
        "never show ours while native close has not completed");
    f.advance(401);
    assert(f.nativeOpen() && !f.step(s.request).eligible, "failed close leaves stock usable");
    assert.equal(f.calls.filter(c => c === "native-hide").length, 1, "failed close does not retry in a loop");
    f.bridge.dispose();
}
{
    const f = fixture(); f.deferHide(true); f.step(); f.status({bIsOpen: true}); const s = f.step();
    f.status({sOverlayKey: "gamescope.other.window"});
    assert(f.nativeOpen() && !f.step(s.request).eligible,
        "a different provider opening before close acknowledgement must remain native");
    assert(!f.calls.includes("native-show"), "never restore the old provider over a new native request");
    f.bridge.dispose();
}
{
    const f = fixture(); const other = () => 42;
    f.api.ShowWindow = other; f.bridge.dispose();
    assert.equal(f.api.ShowWindow, other, "cleanup preserves another tool's later hook");
}
// Reproducible event walks combine real production hooks with independent safety
// properties. Include the seed/trace on failure so every discovered sequence can
// become a focused regression. No real endpoint or user text is involved.
let deadlineChecks = 0, laterDeadlineChecks = 0;
// The 128 original walks keep the older interface's store path; 48 more use
// the newer interface without it. Both must satisfy the same safety properties,
// also when Steam delivers notifications per subscriber, its own handler taking
// all those an action causes before ours gets the first, and when ours gets
// each notification before Steam's handler does (32 walks each).
for (const [statusOnly, delivery, walks] of [[false, "interleaved", 128], [true, "interleaved", 48],
    [true, "per-subscriber", 32], [false, "per-subscriber", 32], [true, "bridge-first", 32],
    [false, "bridge-first", 32]])
for (let seed = 1; seed <= walks; ++seed) {
    let random = seed, previousRequest = 0;
    const next = n => { random = (Math.imul(random, 1664525) + 1013904223) >>> 0; return random % n; };
    const f = fixture(false, seed % 2 === 0, true, seed % 3 === 0, false, false, 0, null, statusOnly),
        trace = [];
    f.perSubscriber(delivery === "per-subscriber");
    f.bridgeFirst(delivery === "bridge-first");
    const opened = key => f.status({bIsOpen: true, sOverlayKey: key,
        bMinimal: true, bDispatchEventsToSteamVR: false});
    // Keep the deadline in the test, independently of the bridge's timer. A new
    // target gets its own deadline; readiness heartbeats cannot extend it.
    let pending;
    const observeRequest = () => {
        const s = f.bridge.diagnostics();
        if (s.active || !(s.eligible || s.closingNative || s.externalCandidate)) pending = null;
        else if (pending?.request !== s.request) pending = {request: s.request, until: f.now() + 400};
    };
    const advanceAndCheck = (ms, later) => {
        const due = pending && f.now() + ms >= pending.until;
        f.advance(ms);
        f.deliver();
        if (due) {
            const s = f.bridge.diagnostics();
            assert(!s.expectedClose || s.closingNative,
                "the one-shot close marker belongs only to an acquiring request");
            f.checkOwnership();
            assert(!s.eligible && !s.closingNative && (f.nativeOpen() || s.externalRestore),
                "every unacknowledged request reaches native or exact-overlay recovery by its deadline");
            ++deadlineChecks;
            if (later) ++laterDeadlineChecks;
        }
    };
    try {
        f.step(); f.api.ShowWindow(); f.deferHide(next(2) === 0);
        opened([MAIN, "gamescope.gamescope-0.window.62", "unknown.overlay",
            "valve.steam.gamepadui.barpopup"][next(4)]);
        f.deliver();
        const candidate = f.bridge.diagnostics().externalCandidate;
        if (candidate && next(2)) f.bridge.prepareExternal(candidate.request, candidate.key);
        f.deliver();
        observeRequest();
        advanceAndCheck(401, false);
        const expiredRequest = f.bridge.diagnostics();
        assert(!expiredRequest.eligible && (f.nativeOpen() || expiredRequest.externalRestore),
            "an unacknowledged request reaches native or exact-overlay recovery by its deadline");
        observeRequest();
        for (let step = 0; step < 160 && f.alive(); ++step) {
            const op = next(17), before = f.bridge.diagnostics();
            trace.push(op);
            switch (op) {
            case 0: f.step(before.request); break;
            case 1: f.step(before.request - 1, true, false, false); break;
            case 2: f.step(0, false); break;
            case 3: opened(MAIN); break;
            case 4: opened("gamescope.gamescope-0.window.62"); break;
            case 5: opened("unknown.overlay"); break;
            case 6: opened("valve.steam.gamepadui.barpopup"); break;
            case 7: f.status({bIsOpen: false}); break;
            case 8: f.api.ShowWindow(); break;
            case 9: f.api.BringToFront(); break;
            case 10: f.newTarget(); break;
            case 11: f.deferHide(next(2) === 0); break;
            case 12: f.bridge.dismiss(before.request); break;
            case 13: f.step(before.request, true, true); break;
            case 14:
                if (before.externalCandidate)
                    f.bridge.prepareExternal(before.request - next(2), before.externalCandidate.key);
                break;
            case 15:
                f.newTarget(); f.manager.SetVirtualKeyboardShownInternal(true); break;
            case 16: advanceAndCheck([16, 50, 100, 401, 901][next(5)], true); break;
            }
            f.deliver();
            const s = f.bridge.diagnostics();
            assert(s.request >= previousRequest, "request identities never go backwards");
            f.checkOwnership();
            assert(!s.expectedClose || s.closingNative,
                "the one-shot close marker belongs only to an acquiring request");
            previousRequest = s.request;
            assert(!s.active || s.eligible && !f.nativeOpen(), "takeover never overlaps native presentation");
            if (f.bridge.expired()) assert.equal(f.nodes.size, 0, "expired leases leave nothing hidden");
            const delivered = f.deliveries.length;
            if (!s.active) assert(!f.bridge.send(s.request, "inactive fixture"), "inactive requests reject input");
            assert(!f.bridge.send(s.request + 1, "stale fixture"), "wrong request identities reject input");
            assert.equal(f.deliveries.length, delivered, "rejected dispatch cannot reach any target");
            if (step % 20 === 19) {
                f.step(0, false);
                assert(f.bridge.expired() && f.nodes.size === 0 && !f.bridge.diagnostics().active,
                    "readiness withdrawal always removes takeover and presentation suppression");
            }
            observeRequest();
        }
        f.bridge.dispose();
        assert(!f.bridge.diagnostics().expectedClose, "dispose cancels any expected close");
        f.checkOwnership();
        assert.equal(f.nodes.size, 0);
        assert(!f.alive() && !f.observing());
        assert.equal(f.manager.HandleVirtualKeyDown, f.oldKey);
        assert.equal(f.manager.SetVRKeyboardOpenForThisInstance, f.oldOpen);
        assert.equal(f.manager.SetVirtualKeyboardShownInternal, f.oldFieldShow);
        assert.equal(f.keyboard.Hide, f.oldHide);
        assert.equal(f.api.ShowWindow, f.oldShow);
        assert.equal(f.api.BringToFront, f.oldFront);
    } catch (error) {
        throw new Error(`${statusOnly ? "notification" : "store"} path, ${delivery}, seed ${seed}, ` +
            `events ${trace.join(",")}: ${error.message}`, {cause: error});
    } finally { f.bridge.dispose(); }
}
assert(laterDeadlineChecks > 0, "random walks must exercise deadlines after their initial request");

// Keep the successor and its subscription live while a game present at
// handoff closes. Only weak references to the closed window should remain.
function closeGameAfterUpdate() {
    const f = fixture(false, false, false, false, false, false, 0, "own", true);
    owned(f);
    const game = f.addWindow();
    f.step();
    assert.notEqual(game.manager.SetVRKeyboardOpenForThisInstance, game.originals.open);
    f.bridge.dispose();
    f.advance(1400, false);
    f.successor(3000);
    newTargetAfterHandBack(f);
    const {request} = f.step();
    assert(f.step(request).active);
    f.closeWindow();
    f.step(request);
    assert.equal(game.manager.SetVRKeyboardOpenForThisInstance, game.originals.open);
    return {f, manager: new WeakRef(game.manager), view: new WeakRef(game.manager.m_ownerWindow)};
}

async function checkListenerLifetime() {
    const {f, manager, view} = closeGameAfterUpdate();
    // WeakRef keeps its target alive through the turn that created it.
    for (let i = 0; i < 5; ++i) {
        await new Promise(resolve => setImmediate(resolve));
        global.gc();
    }
    assert(!manager.deref(), "the transferred listener must release the closed game manager");
    assert(!view.deref(), "the transferred listener must release the closed game window");
    assert.equal(f.subscribers(), 1);
    f.bridge.dispose();
    f.advance(61000, false);
    assert.equal(f.subscribers(), 0);
}
async function finish() {
    if (global.gc) {
        await checkListenerLifetime();
        console.log("Transferred listener released the closed game manager and window.");
    }
    console.log(`Native bridge: lifecycle regressions, 304 seeded event sequences and ${deadlineChecks} request deadlines (${laterDeadlineChecks} after initial setup) passed.`);
}
finish().catch(error => { console.error(error); process.exitCode = 1; });
