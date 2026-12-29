"""Exercise the worker and UI over isolated TLS with synthetic VR routes and code window."""
import asyncio
import importlib.util
import socket
import sys
from pathlib import Path

source = Path(__file__).resolve().parents[1] / "sync/keyboard_sync.py"
spec = importlib.util.spec_from_file_location("keyboard_sync", source)
sync = importlib.util.module_from_spec(spec)
spec.loader.exec_module(sync)


def normalized_import(pc, sock):
    # Send sparse defaults through the real native writer, then simulate
    # losing the saved reply before the worker could record it.
    sock.settimeout(8)
    route = sock.recv(768).split()
    assert route[0] == b"route"
    frame = sync.Replica(pc.config.parent / "fresh", pc.models, "frame")
    offer = frame.local()
    before = pc.local()
    marks = pc.stamps()
    assert before[0] != offer[0] and before[1] != offer[1]
    receipts = pc.stage(offer, marks, "1")
    pc.begin_import([pc.version()[0] + 1, "frame"], offer, link="previous", receipts=receipts)
    sock.send(b"apply " + route[1] + b" 1")
    assert sock.recv(768).startswith(b"saved 1 ")
    restarted = sync.Replica(pc.config, pc.models, "pc")
    assert all(a != b for a, b in zip(marks, restarted.stamps()))
    if pc.config.name == "retained":
        assert before[0]["hide_numpad"] and not restarted.local()[0]["hide_numpad"]
        assert restarted.local()[1] == before[1] and before[1]["profiles"][0]["remote_runs"]
        assert restarted.saved_by_app(restarted.meta["pending"], "shortcuts")
    else:
        assert restarted.local() == [before[0], offer[1]]
    restarted.recover_source({"other": {}}, True)
    assert not restarted.recovering()
    (pc.config / "recovered").touch()


async def run():
    role, config, models, *options = sys.argv[1:]
    r = sync.Replica(Path(config), Path(models), role)
    if r.config.name in ("normalized", "retained"):
        normalized_import(r, socket.socket(fileno=3))
        return
    root = r.config.parent
    port = root / "port"
    ui = sync.Control(socket.socket(fileno=3))
    service = sync.Service(r, ui)
    if "--offline" in options:
        await ui.listen()
        return

    if role == "frame":
        ctx, fingerprint = sync.server_context(r.root)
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
        await asyncio.gather(ui.listen(), service.pc())


if __name__ == "__main__":
    asyncio.run(run())
