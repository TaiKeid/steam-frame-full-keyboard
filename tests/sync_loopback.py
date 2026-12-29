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


async def run():
    role, config, models, *options = sys.argv[1:]
    r = sync.Replica(Path(config), Path(models), role)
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
