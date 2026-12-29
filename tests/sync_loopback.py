"""Exercise the worker and UI over isolated TLS with synthetic VR routes and code window."""
import asyncio
import importlib.util
import json
import socket
import sys
import time
from pathlib import Path

source = Path(__file__).resolve().parents[1] / "sync/keyboard_sync.py"
spec = importlib.util.spec_from_file_location("keyboard_sync", source)
sync = importlib.util.module_from_spec(spec)
spec.loader.exec_module(sync)


def native_import(pc, sock, route, offer, serial, acknowledge=True, setup=None):
    revision = [max(pc.version()[0], *pc.stamps()) + 1, "frame"]
    retry = pc.retry_data(offer, revision, setup)
    receipts = pc.stage(retry, pc.stamps(), serial)
    pc.begin_import(revision, offer, setup, "previous", retry, receipts)
    sock.send(b"apply " + route + b" " + serial.encode())
    reply = sock.recv(768).decode().split()
    assert reply[1] == serial and reply[0] in ("saved", "write-failed")
    if acknowledge:
        assert reply[0] == "saved"
        pc.finish_import(revision, offer, reply[2:], retry != offer, setup)


def private_changes(pc, bars):
    profile = bars["profiles"][0]
    buttons = profile["buttons"]
    key, run, macro = buttons
    assert run["action"]["kind"] == "run"
    before = pc.local()[1]

    def compare(expected):
        sync.write(pc.files[1], bars)  # Deliberately rewrites JSON in sorted key order.
        assert (pc.local()[1] == before) == expected
        assert pc.saved_by_app(pc.meta["pending"], "shortcuts", check_profiles=True) == expected

    compare(True)
    run["action"] = {"kind": "run", "command": "never-executed-test-value"}
    compare(True)
    run["action"] = {"kind": "run", "script": "another-test.sh"}
    compare(True)
    buttons.insert(0, buttons.pop(1))
    compare(True)
    buttons[1], buttons[2] = buttons[2], buttons[1]
    compare(False)
    buttons[1], buttons[2] = buttons[2], buttons[1]
    macro["action"]["steps"].reverse()
    compare(False)
    macro["action"]["steps"].reverse()
    ref = profile["remote_buttons"][0]
    owner = ref["owner"]
    ref["owner"] = profile["remote_runs"][0] = "c" * 32
    compare(False)
    ref["owner"] = profile["remote_runs"][0] = owner
    run["label"] = "Changed"
    compare(False)
    run["label"] = "Private"
    original_id = run["run_id"]
    run["run_id"] = "d" * 32
    compare(False)
    run["run_id"] = original_id
    key["action"]["chords"][0]["key"] = "KeyZ"
    compare(False)
    key["action"]["chords"][0]["key"] = "KeyA"
    compare(True)
    # Reload the changed local action and placement into the native app
    # before it merges the reverted offer. No button is activated.
    reload_file = pc.config / "reload"
    reload_file.touch()
    deadline = time.monotonic() + 5
    while reload_file.exists():
        assert time.monotonic() < deadline
        time.sleep(.01)


def reverted_rename(pc, frame, sock, route):
    # Lose the network acknowledgment of A. The host fixture then fails
    # the preferences write for B while saving B under its migrated GUID.
    button = {"label": "鍵 / Test", "action": {"kind": "keys", "chords": [{"key": "KeyA"}]}}
    profile = {"id": "p1", "name": "A", "buttons": [button]}
    if pc.config.name == "private":
        profile["buttons"].extend([
            {"label": "Remote", "run_id": "a" * 32, "action": {"kind": "run"}},
            {"label": "Macro", "action": {"kind": "macro", "steps": [
                {"keys": [{"key": "KeyC", "modifiers": ["ControlLeft"]}]}, {"wait_ms": 200}],
                "repeat": {"mode": "times", "count": 2}}}])
    sync.write(frame.files[1], {"schema_version": 1, "profiles": [profile]})
    first = frame.local()
    native_import(pc, sock, route, first, "1", setup="previous")
    assert pc.completed_copy("previous", "frame", first)
    original = pc.local()
    second = [{**first[0], "hide_numpad": True},
              {**first[1], "profiles": [{**first[1]["profiles"][0], "name": "B"}]}]
    native_import(pc, sock, route, second, "2", acknowledge=False, setup="previous")
    assert pc.local()[0] == original[0] and pc.local()[1]["profiles"][0]["name"] == "B"
    restarted = sync.Replica(pc.config, pc.models, "pc")
    assert restarted.saved_by_app(restarted.meta["pending"], "shortcuts", check_profiles=True)
    # Picker and private changes must not revive B. A PC rename survives.
    edited = pc.config.name == "edited"
    bars = sync.read(pc.files[1], {})
    bars["free_profile"] = bars["profiles"][0]["id"]
    if edited:
        bars["profiles"][0]["name"] = "Local"
    if pc.config.name == "private":
        private_changes(restarted, bars)
    else:
        pc.files[1].write_text(json.dumps(bars))
    assert restarted.saved_by_app(restarted.meta["pending"], "shortcuts", check_profiles=True) != edited
    native_import(restarted, sock, route, first, "3", setup="previous")
    saved = restarted.local()[1]["profiles"][0]
    assert saved["id"] == original[1]["profiles"][0]["id"]
    assert saved["name"] == ("Local" if edited else "A")
    if pc.config.name == "private":
        actual = sync.read(pc.files[1], {})["profiles"][0]["buttons"]
        assert actual[0]["action"] == {"kind": "run", "script": "another-test.sh"}
        assert actual[1] == button
        assert b"another-test.sh" not in sync.encode(saved)
    assert not restarted.recovering()


def normalized_import(pc, sock):
    # Send sparse defaults through the real native writer, then simulate
    # losing the saved reply before the worker could record it.
    sock.settimeout(8)
    route = sock.recv(768).split()
    assert route[0] == b"route"
    frame = sync.Replica(pc.config.parent / "fresh", pc.models, "frame")
    if pc.config.name in ("reverted", "edited", "private"):
        reverted_rename(pc, frame, sock, route[1])
        return
    if pc.config.name == "repeated":
        # The original p1 arrives again before the headset learns its GUID.
        sync.write(frame.files[1], {"schema_version": 1, "profiles": [
            {"id": "p1", "name": "Work", "buttons": []}]})
        native_import(pc, sock, route[1], frame.local(), "1")
        assert pc.local()[1]["profiles"][0]["id"] == frame.local()[1]["profiles"][0]["migration_id"]
        sync.write(frame.files[0], {**frame.local()[0], "hide_numpad": True})
    offer = frame.local()
    before = pc.local()
    marks = pc.stamps()
    assert before[0] != offer[0] and before[1] != offer[1]
    native_import(pc, sock, route[1], offer, "2", acknowledge=False)
    restarted = sync.Replica(pc.config, pc.models, "pc")
    assert all(a != b for a, b in zip(marks, restarted.stamps()))
    if pc.config.name == "repeated":
        assert not before[0]["hide_numpad"] and restarted.local()[0]["hide_numpad"]
        assert restarted.local()[1] == before[1]
        assert restarted.saved_by_app(restarted.meta["pending"], "shortcuts")
    elif pc.config.name == "retained":
        assert before[0]["hide_numpad"] and not restarted.local()[0]["hide_numpad"]
        assert restarted.local()[1] == before[1] and before[1]["profiles"][0]["remote_runs"]
        assert restarted.saved_by_app(restarted.meta["pending"], "shortcuts")
    else:
        assert restarted.local() == [before[0], offer[1]]
    restarted.recover_source({"other": {}}, True)
    assert not restarted.recovering()


async def run():
    role, config, models, *options = sys.argv[1:]
    r = sync.Replica(Path(config), Path(models), role)
    if r.config.name in ("normalized", "retained", "repeated", "reverted", "edited", "private"):
        normalized_import(r, socket.socket(fileno=3))
        (r.config / "recovered").touch()
        return
    root = r.config.parent
    port = root / "port"
    ui = sync.Control(socket.socket(fileno=3))
    service = sync.Service(r, ui)
    if "--offline" in options:
        await ui.listen()
        return

    companion = (root / "test-companion").exists()
    if companion:
        # Synthetic consent and routing apply only to this isolated worker.
        token = "b" * 64
        commitment = sync.digest(token.encode())
        key = commitment[:16]
        if role == "frame":
            sync.stream_host = lambda: None
            sync.remote_play_host = lambda pid: "127.0.0.1" if pid == 123 else None
            service.links.saved[key] = {"name": "PC", "commitment": commitment}
        else:
            async def only_local():
                return {"127.0.0.1"}
            service.playing_addresses = only_local
            service.links.saved[key] = {"name": "Steam Frame", "device": "a" * 64,
                                        "initial": "auto", "token": token,
                                        "certificate": (root / "test-pin").read_text()}
        service.links.publish()

    if role == "frame":
        ctx, fingerprint = sync.server_context(r.root)
        if companion:
            (root / "test-pin").write_text(fingerprint)
        if not companion:
            sync.stream_host = lambda: "127.0.0.1" if (root / "stream").exists() else None
        sync.secrets.randbelow = lambda _: 12345

        async def display(_):
            path = root / "window"
            path.touch()
            try:
                while not (root / "close").exists():
                    await asyncio.sleep(.02)
                (root / "close").unlink()
                return 2
            finally:
                path.unlink()

        service.window = display

        async def accept(reader, writer):
            await service.serve_one(reader, writer, fingerprint)

        server = await asyncio.start_server(accept, "127.0.0.1", 0, ssl=ctx)
        port.write_text(str(server.sockets[0].getsockname()[1]))
        ui.state("ready")
        async with server:
            await ui.listen()
    else:
        async def addresses():
            return ["127.0.0.1"]

        service.addresses = addresses
        sync.PORT = int(port.read_text())
        # Match the production worker's lifetime. A crashed keyboard
        # closes its control socket even without a graceful shutdown.
        tasks = [asyncio.create_task(ui.listen()), asyncio.create_task(service.pc())]
        done, pending = await asyncio.wait(tasks, return_when=asyncio.FIRST_COMPLETED)
        for task in pending:
            task.cancel()
        for task in done:
            task.result()


if __name__ == "__main__":
    asyncio.run(run())
